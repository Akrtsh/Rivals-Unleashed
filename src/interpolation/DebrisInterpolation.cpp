// SPDX-License-Identifier: MIT
#include "interpolation/DebrisInterpolation.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "frostbite/HavokPhysicsFix.h"

#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ru::interp {
namespace {

ru::hooks::StripedCallCounter g_activeDebrisCalls{};
std::atomic<bool>             g_installed{false};

ru::NoDestruct<SafetyHookMid> g_breakableLaunchClampMidHook{};
ru::NoDestruct<SafetyHookMid> g_breakableSkipVelMidHook{};
ru::NoDestruct<SafetyHookMid> g_breakableSkipShardMidHook{};
ru::NoDestruct<SafetyHookMid> g_debrisActivateBudgetMidHook{};
ru::NoDestruct<SafetyHookMid> g_debrisManagerUpdateMidHook{};
ru::NoDestruct<SafetyHookMid> g_debrisPollUninitGuardMidHook{};

constexpr uint32_t  kMaxDebrisShardsPerTick      = 40u;
constexpr size_t    kDebrisBudgetSlotCount       = 2u; // [0] = Client, [1] = Server
constexpr uint64_t  kDebrisStateInitBit          = (1ULL << 63);
constexpr uintptr_t kDebrisMgrTransitionSentinel = 1ULL;

struct DebrisManagerBudgetSlot {
    std::atomic<uintptr_t> mgr{0ULL};
    std::atomic<uint64_t>  packedState{0ULL};
};

DebrisManagerBudgetSlot g_debrisBudgetSlots[kDebrisBudgetSlotCount]{};

inline uint64_t PackDebrisBudgetState(uint32_t budgetTickId, int32_t rem) noexcept {
    const uint32_t clampedRem = (rem > 0) ? static_cast<uint32_t>(rem) : 0u;
    return kDebrisStateInitBit |
           (static_cast<uint64_t>(clampedRem & 0x7FFFFFFFu) << 32) |
           static_cast<uint64_t>(budgetTickId);
}

inline void UnpackDebrisBudgetState(
    uint64_t packed, bool& outInit, uint32_t& outBudgetTickId, int32_t& outRem) noexcept {
    outInit         = (packed & kDebrisStateInitBit) != 0ULL;
    outBudgetTickId = static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
    outRem          = static_cast<int32_t>((packed >> 32) & 0x7FFFFFFFULL);
}

DebrisManagerBudgetSlot* GetDebrisBudgetSlot(uintptr_t mgrAddr) noexcept {
    uint32_t stateFlags = 0u;
    if (!ru::seh::IsPlausibleUserPtr(mgrAddr) ||
        !ru::seh::SafeReadU32(mgrAddr + 0xF0ULL, stateFlags)) {
        return nullptr;
    }
    const size_t slotIdx = ((stateFlags & 4u) != 0u) ? 1u : 0u;
    DebrisManagerBudgetSlot* slot = &g_debrisBudgetSlots[slotIdx];

    uintptr_t cur = slot->mgr.load(std::memory_order_acquire);
    while (cur != mgrAddr) {
        if (cur == kDebrisMgrTransitionSentinel) {
            YieldProcessor();
            cur = slot->mgr.load(std::memory_order_acquire);
            continue;
        }
        if (slot->mgr.compare_exchange_weak(
                cur,
                kDebrisMgrTransitionSentinel,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            slot->packedState.store(0ULL, std::memory_order_release);
            slot->mgr.store(mgrAddr, std::memory_order_release);
            break;
        }
    }
    return slot;
}

} // namespace

void InstallDebrisInterpolation() noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // Breakables & Debris responsiveness fixes (SP & MP safe; all client-local Havok/Debris):
    //   a) sub_14026B680 @ 0x14026B6F5: raise 80 mph (35.7624 m/s) launch clamp to 110 m/s (~246 mph)
    //      only for ClientPartComponent (0x14026B633, detached vehicle parts), keeping vanilla 80 mph
    //      for roadside ClientStaticModelGroupMember (0x14026B545) NoCollision props and splinters.
    //      At 0x14026B7E0, skip the premature setLinearVelocity overwrite for colliding roadside
    //      ClientDynamicModelEntity props ((flags & 0x200000) && !(flags & 0x400000)) when Effect-world
    //      swept collision is active so the car shadow hull strikes the prop in the same tick.
    //      At 0x14026B766, skip scatterDetachedShards for colliding roadside ClientDebrisCluster
    //      instances (DebrisClusterData::NoCollision == 0) for the same reason.
    //   b) sub_1401D0240 @ 0x1401D02E2: raise Havok debris activation budget from [2, 6] to [8, 16]/frame.
    //   c) DebrisManager::update (0x1401D1FD0) @ 0x1401D2041: poll Havok VFI transforms (0x1401D2780)
    //      BEFORE pushing to MeshStreamingManager::setInstanceTransform (0x1401CFF90 -> 0x1405DB180)
    //      to remove 1-frame stale render lag, and preserve the single vanilla [DebrisSystem+0x100]->vt[2]
    //      drain call when the deque is non-empty.
    constexpr uintptr_t kAddrBreakableLoadClamp   = 0x14026B6ECULL;
    constexpr uintptr_t kAddrBreakableLaunchHook  = 0x14026B6F5ULL;
    constexpr uintptr_t kAddrBreakableClampConst  = 0x14142A8ACULL;
    constexpr uint8_t   kSigBreakableLoadClamp[9] = {
        0xF3, 0x44, 0x0F, 0x10, 0x05, 0xB7, 0xF1, 0x1B, 0x01,
    };
    constexpr uint8_t kSigBreakableLaunchHook[11] = {
        0x0F, 0x57, 0xFF, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    float vanillaClampMps = 0.0f;
    const bool okClampConst =
        ru::seh::SafeReadF32(kAddrBreakableClampConst, vanillaClampMps) &&
        std::fabs(vanillaClampMps - 35.7624f) < 0.01f;
    constexpr uintptr_t kRetAddrPartComponentVel       = 0x14026B633ULL;
    constexpr uintptr_t kRetAddrStaticModelGroupVel    = 0x14026B545ULL;
    // orig_rsp + 0x78 (push r14 + sub rsp, 0x70), shifted +8 by SafetyHookMid trampoline push.
    constexpr uintptr_t kApplyDetachedVelRetAddrOffset = 0x78ULL + ru::hooks::kSafetyHookMidRspShift;
    constexpr uintptr_t kAddrBreakableSetVelSite   = 0x14026B7E0ULL;
    constexpr uintptr_t kAddrBreakableSetVelResume = 0x14026B7EEULL;
    constexpr uint8_t   kSigBreakableSetVel[14]    = {
        0x0F, 0x29, 0x4C, 0x24, 0x30,             // movaps xmmword ptr [rsp + 0x30], xmm1
        0x48, 0x8B, 0x00,                         // mov rax, qword ptr [rax]
        0xFF, 0x90, 0x70, 0x01, 0x00, 0x00,       // call qword ptr [rax + 0x170]
    };
    constexpr uintptr_t kAddrBreakableScatterSite   = 0x14026B766ULL;
    constexpr uintptr_t kAddrBreakableScatterResume = 0x14026B770ULL;
    constexpr uint8_t   kSigBreakableScatter[10]    = {
        0x0F, 0x29, 0x4C, 0x24, 0x20,             // movaps xmmword ptr [rsp + 0x20], xmm1
        0xE8, 0x20, 0x09, 0xF6, 0xFF,             // call 0x1401CC090 (scatterDetachedShards)
    };
    constexpr uintptr_t kAddrDebrisBudgetHook    = 0x1401D02E2ULL;
    constexpr uint8_t   kSigDebrisBudgetHook[16] = {
        0x4D, 0x8D, 0xB5, 0x10, 0x02, 0x00, 0x00, 0x49,
        0x8B, 0x56, 0x08, 0x49, 0x2B, 0x16, 0x48, 0xC1,
    };
    const ru::hooks::MidHookSpec kBreakableSpecs[] = {
        {
            &g_breakableLaunchClampMidHook,
            kAddrBreakableLaunchHook,
            0x14026B6E3ULL,
            0x14026B814ULL,
            kSigBreakableLaunchHook,
            sizeof(kSigBreakableLaunchHook),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeDebrisCalls);
                uintptr_t retAddr = 0ULL;
                if (!ru::seh::SafeReadPtr(ctx.rsp + kApplyDetachedVelRetAddrOffset, retAddr) ||
                    retAddr != kRetAddrPartComponentVel) {
                    return;
                }
                constexpr float kRaisedBreakableLaunchSpeedMps = 110.0f; // ~246 mph
                if (std::isfinite(ctx.xmm8.f32[0]) && ctx.xmm8.f32[0] < kRaisedBreakableLaunchSpeedMps) {
                    ctx.xmm8.f32[0] = kRaisedBreakableLaunchSpeedMps;
                }
            },
            "BreakableLaunchClamp",
            true,
        },
        {
            &g_breakableSkipVelMidHook,
            kAddrBreakableSetVelSite,
            0x14026B6E3ULL,
            0x14026B814ULL,
            kSigBreakableSetVel,
            sizeof(kSigBreakableSetVel),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeDebrisCalls);
                if (!ru::frostbite::IsDynamicModelSweptCollisionEnabled()) {
                    return;
                }
                uintptr_t retAddr = 0ULL;
                if (!ru::seh::SafeReadPtr(ctx.rsp + kApplyDetachedVelRetAddrOffset, retAddr) ||
                    retAddr != kRetAddrStaticModelGroupVel) {
                    return;
                }
                uint32_t physFlags = 0u;
                if (!ru::seh::IsPlausibleUserPtr(ctx.rcx) ||
                    !ru::seh::SafeReadU32(ctx.rcx + 0x38ULL, physFlags)) {
                    return;
                }
                if ((physFlags & 0xF0u) == 0x30u &&
                    (physFlags & 0x200000u) != 0u &&
                    (physFlags & 0x400000u) == 0u) {
                    ctx.rip = kAddrBreakableSetVelResume;
                }
            },
            "BreakableSkipVelOverwrite",
            true,
        },
        {
            &g_breakableSkipShardMidHook,
            kAddrBreakableScatterSite,
            0x14026B6E3ULL,
            0x14026B814ULL,
            kSigBreakableScatter,
            sizeof(kSigBreakableScatter),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeDebrisCalls);
                if (!ru::frostbite::IsDynamicModelSweptCollisionEnabled()) {
                    return;
                }
                uintptr_t retAddr = 0ULL;
                if (!ru::seh::SafeReadPtr(ctx.rsp + kApplyDetachedVelRetAddrOffset, retAddr) ||
                    retAddr != kRetAddrStaticModelGroupVel) {
                    return;
                }
                uintptr_t clusterData = 0ULL;
                uint8_t noCollision = 1u;
                if (!ru::seh::IsPlausibleUserPtr(ctx.rbx) ||
                    !ru::seh::SafeReadPtr(ctx.rbx + 0x30ULL, clusterData) ||
                    !ru::seh::IsPlausibleUserPtr(clusterData) ||
                    !ru::seh::SafeReadU8(clusterData + 0x104ULL, noCollision)) {
                    return;
                }
                if (noCollision == 0u) {
                    ctx.rip = kAddrBreakableScatterResume;
                }
            },
            "BreakableSkipShardScatter",
            true,
        },
        {
            &g_debrisActivateBudgetMidHook,
            kAddrDebrisBudgetHook,
            0x1401D0240ULL,
            0x1401D07EFULL,
            kSigDebrisBudgetHook,
            sizeof(kSigDebrisBudgetHook),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeDebrisCalls);

                uintptr_t qBeg = 0ULL;
                uintptr_t qEnd = 0ULL;
                if (!ru::seh::IsPlausibleUserPtr(ctx.r13) ||
                    !ru::seh::SafeReadPtr(ctx.r13 + 0x210ULL, qBeg) ||
                    !ru::seh::SafeReadPtr(ctx.r13 + 0x218ULL, qEnd) ||
                    qEnd <= qBeg) {
                    return;
                }
                const uint64_t pending = (qEnd - qBeg) >> 7;
                if (pending == 0ULL) {
                    return;
                }

                uint32_t tickId = 0u;
                if (!ru::seh::IsPlausibleUserPtr(ctx.rbx) ||
                    !ru::seh::SafeReadU32(ctx.rbx + 0xE4ULL, tickId)) {
                    return;
                }
                DebrisManagerBudgetSlot* slot = GetDebrisBudgetSlot(ctx.rbx);
                if (!slot) {
                    return;
                }

                // Never defer to 0 on initial cluster break (activated == 0);
                // updateActiveShards destroys 0-active-shard clusters and leaks +0xEC.
                bool hasActiveShards = false;
                uintptr_t partHandleBuf = 0ULL;
                int32_t partCap = 0;
                int32_t partUnactivated = 0;
                if (ru::seh::SafeReadPtr(ctx.r13 + 0xD0ULL, partHandleBuf) &&
                    ru::seh::IsPlausibleUserPtr(partHandleBuf) &&
                    ru::seh::SafeReadI32(partHandleBuf + 0x0ULL, partCap) &&
                    ru::seh::SafeReadI32(partHandleBuf + 0x4ULL, partUnactivated)) {
                    hasActiveShards = (partCap > partUnactivated);
                }

                const float rawBudget = ctx.xmm1.f32[0];
                uint32_t raised = 8u;
                if (std::isfinite(rawBudget) && rawBudget > 8.0f) {
                    raised = (rawBudget >= 16.0f) ? 16u : static_cast<uint32_t>(rawBudget);
                }
                const uint32_t vanilla = static_cast<uint32_t>(ctx.rax);
                uint32_t desired = (raised > vanilla) ? raised : vanilla;
                if (pending < static_cast<uint64_t>(desired)) {
                    desired = static_cast<uint32_t>(pending);
                }

                uint32_t granted = 0u;
                uint64_t expected = slot->packedState.load(std::memory_order_acquire);
                for (;;) {
                    bool init = false;
                    uint32_t budgetTick = 0u;
                    int32_t rem = 0;
                    UnpackDebrisBudgetState(expected, init, budgetTick, rem);

                    const int32_t tickDiff = static_cast<int32_t>(tickId - budgetTick);
                    if (!init || tickDiff > 0 || tickDiff < -1) {
                        budgetTick = tickId;
                        rem = static_cast<int32_t>(kMaxDebrisShardsPerTick);
                    }

                    if (rem <= 0) {
                        if (hasActiveShards) {
                            granted = 0u;
                            break;
                        }
                        granted = 1u;
                        const uint64_t nextState = PackDebrisBudgetState(budgetTick, 0);
                        if (expected == nextState ||
                            slot->packedState.compare_exchange_weak(
                                expected, nextState, std::memory_order_acq_rel, std::memory_order_acquire)) {
                            break;
                        }
                        continue;
                    }

                    granted = (desired <= static_cast<uint32_t>(rem))
                        ? desired
                        : static_cast<uint32_t>(rem);
                    const int32_t nextRem = rem - static_cast<int32_t>(granted);
                    const uint64_t nextState = PackDebrisBudgetState(budgetTick, nextRem);
                    if (slot->packedState.compare_exchange_weak(
                            expected, nextState, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        break;
                    }
                }

                if (granted == 0u) {
                    // Compensate the unconditional +8.0f tail add to m_lightProbeUpdateTime (+0x254).
                    float probeTime = 0.0f;
                    if (ru::seh::SafeReadF32(ctx.r13 + 0x254ULL, probeTime) &&
                        std::isfinite(probeTime)) {
                        (void)ru::seh::WriteFieldSafeNoProtect<float>(
                            ctx.r13 + 0x254ULL, probeTime - 8.0f);
                    }
                    ctx.rax = 0ULL;
                    return;
                }

                ctx.rax = static_cast<uintptr_t>(granted);
            },
            "DebrisActivationBudget",
            true,
        },
    };

    if (okClampConst &&
        ru::hooks::VerifyPrologueBytes(
            kAddrBreakableLoadClamp, kSigBreakableLoadClamp, sizeof(kSigBreakableLoadClamp),
            "BreakableLaunchClampLoad")) {
        (void)ru::hooks::InstallMidHookTable(&kBreakableSpecs[0], 1u);
    } else {
        ru::log::Warn(
            "DebrisInterpolation: BreakableLaunchClamp signature/const mismatch (const=%.4f); skipping.",
            vanillaClampMps);
    }
    (void)ru::hooks::InstallMidHookTable(&kBreakableSpecs[1], 3u);

    constexpr uintptr_t kAddrDebrisMgrReorderHook = 0x1401D2041ULL;
    constexpr uintptr_t kAddrDebrisMgrPollVfi     = 0x1401D2780ULL;
    constexpr uintptr_t kAddrDebrisMgrPushPool    = 0x1401CFF90ULL;
    constexpr uint8_t   kSigDebrisMgrReorder[20]  = {
        0x0F, 0x28, 0xCE, 0x48, 0x8B, 0xCB, 0xE8, 0x44, 0xDF, 0xFF,
        0xFF, 0x48, 0x8B, 0x8B, 0x00, 0x01, 0x00, 0x00, 0x48, 0x8B,
    };
    constexpr uint8_t kSigDebrisMgrPollVfi[16] = {
        0x48, 0x8B, 0xC4, 0x53, 0x57, 0x41, 0x55, 0x48,
        0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8B,
    };
    constexpr uint8_t kSigDebrisMgrPushPool[16] = {
        0x48, 0x8B, 0xC4, 0x53, 0x56, 0x57, 0x41, 0x54,
        0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x0F,
    };
    if (ru::hooks::VerifyPrologueBytes(
            kAddrDebrisMgrPollVfi, kSigDebrisMgrPollVfi, sizeof(kSigDebrisMgrPollVfi),
            "DebrisManagerPollVfi") &&
        ru::hooks::VerifyPrologueBytes(
            kAddrDebrisMgrPushPool, kSigDebrisMgrPushPool, sizeof(kSigDebrisMgrPushPool),
            "DebrisManagerPushPool")) {
        const ru::hooks::MidHookSpec kReorderSpec{
            &g_debrisManagerUpdateMidHook,
            kAddrDebrisMgrReorderHook,
            0x1401D1FD0ULL,
            0x1401D207EULL,
            kSigDebrisMgrReorder,
            sizeof(kSigDebrisMgrReorder),
            [](SafetyHookContext& ctx) {
                ru::hooks::ScopedStripedActiveCall activeGuard(g_activeDebrisCalls);
                if (!ru::seh::IsPlausibleUserPtr(ctx.rbx)) {
                    return;
                }
                void* mgr = reinterpret_cast<void*>(ctx.rbx);
                const float dt = ctx.xmm6.f32[0];
                using DebrisStepFn  = void(__fastcall*)(void*, float);
                using DebrisDrainFn = void(__fastcall*)(void*);
                auto pollVfi  = reinterpret_cast<DebrisStepFn>(0x1401D2780ULL);
                auto pushPool = reinterpret_cast<DebrisStepFn>(0x1401CFF90ULL);

                // Poll current-frame Havok VFI transforms before pushing them to MeshStreamingManager::setInstanceTransform.
                pollVfi(mgr, dt);
                pushPool(mgr, dt);

                // Reset this manager's budget for the upcoming frame after pushPool finishes
                // so draining to 0 during post-frame update does not starve next-frame breaks.
                uint32_t curTick = 0u;
                if (ru::seh::SafeReadU32(ctx.rbx + 0xE4ULL, curTick)) {
                    if (DebrisManagerBudgetSlot* slot = GetDebrisBudgetSlot(ctx.rbx)) {
                        slot->packedState.store(
                            PackDebrisBudgetState(curTick + 1u, static_cast<int32_t>(kMaxDebrisShardsPerTick)),
                            std::memory_order_release);
                    }
                }

                // Vanilla calls [mgr+0x100]->vt[2] once after the pool push. Checking head != tail
                // avoids unnecessary indirect calls on the normally empty queue.
                uintptr_t queuePtr = 0;
                if (ru::seh::SafeReadPtr(ctx.rbx + 0x100ULL, queuePtr) &&
                    ru::seh::IsPlausibleUserPtr(queuePtr)) {
                    uintptr_t vtablePtr = 0;
                    uintptr_t drainVa   = 0;
                    uintptr_t head      = 0;
                    uintptr_t tail      = 0;
                    if (ru::seh::SafeReadPtr(queuePtr, vtablePtr) &&
                        ru::seh::IsPlausibleUserPtr(vtablePtr) &&
                        ru::seh::SafeReadPtr(vtablePtr + 0x10ULL, drainVa) &&
                        ru::seh::IsPlausibleUserPtr(drainVa) &&
                        ru::seh::SafeReadPtr(queuePtr + 0x30ULL, head) &&
                        ru::seh::SafeReadPtr(queuePtr + 0x50ULL, tail) &&
                        head != tail) {
                        auto drainFn = reinterpret_cast<DebrisDrainFn>(drainVa);
                        drainFn(reinterpret_cast<void*>(queuePtr));
                    }
                }

                // Resume at `0x1401D2064: mov bl, 1` -> SRW unlock -> epilogue.
                ctx.rip = 0x1401D2064ULL;
            },
            "DebrisManagerUpdateReorder",
            true,
        };
        (void)ru::hooks::InstallMidHookTable(&kReorderSpec, 1u);
    }

    // DebrisManager::pollPhysicsTransforms skips writing [rsp+0x20..0x5F] when
    // (rbp->flags & 0xF) != 7, leaving uninitialized stack garbage copied to [rsi+0x00..0x3F].
    // Seed [origRsp+0x20..0x5F] from the existing transform at [rsi+0x00..0x3F] in that case.
    constexpr uintptr_t kAddrDebrisPollChunkBeg  = 0x1401D27A8ULL;
    constexpr uintptr_t kAddrDebrisPollChunkEnd  = 0x1401D296EULL;
    constexpr uintptr_t kAddrDebrisPollCheckSite = 0x1401D2818ULL;
    constexpr uint8_t   kSigDebrisPollCheck[9]   = {
        0x45, 0x0F, 0xB6, 0xF4, // movzx r14d, r12b
        0x83, 0xE0, 0x0F,       // and eax, 0xf
        0x3C, 0x07,             // cmp al, 7
    };
    const ru::hooks::MidHookSpec kPollGuardSpec{
        &g_debrisPollUninitGuardMidHook,
        kAddrDebrisPollCheckSite,
        kAddrDebrisPollChunkBeg,
        kAddrDebrisPollChunkEnd,
        kSigDebrisPollCheck,
        sizeof(kSigDebrisPollCheck),
        [](SafetyHookContext& ctx) {
            ru::hooks::ScopedStripedActiveCall activeGuard(g_activeDebrisCalls);
            if ((ctx.rax & 0xFULL) == 7ULL || !ru::seh::IsPlausibleUserPtr(ctx.rsi)) {
                return;
            }
            uintptr_t existingTransform[8]{};
            for (size_t i = 0u; i < 8u; ++i) {
                if (!ru::seh::SafeReadPtr(ctx.rsi + i * sizeof(uintptr_t), existingTransform[i])) {
                    return;
                }
            }
            const uintptr_t origRsp = ctx.rsp + ru::hooks::kSafetyHookMidRspShift;
            for (size_t i = 0u; i < 8u; ++i) {
                (void)ru::seh::WriteFieldSafeNoProtect<uintptr_t>(
                    origRsp + 0x20ULL + i * sizeof(uintptr_t), existingTransform[i]);
            }
        },
        "DebrisPollUninitGuard",
        true,
    };
    (void)ru::hooks::InstallMidHookTable(&kPollGuardSpec, 1u);

    ru::log::Debug(
        "DebrisInterpolation: installed (launch=%d/skipVel=%d/skipShard=%d/budget=%d/debrisOrder=%d/pollGuard=%d).",
        static_cast<bool>(*g_breakableLaunchClampMidHook) ? 1 : 0,
        static_cast<bool>(*g_breakableSkipVelMidHook) ? 1 : 0,
        static_cast<bool>(*g_breakableSkipShardMidHook) ? 1 : 0,
        static_cast<bool>(*g_debrisActivateBudgetMidHook) ? 1 : 0,
        static_cast<bool>(*g_debrisManagerUpdateMidHook) ? 1 : 0,
        static_cast<bool>(*g_debrisPollUninitGuardMidHook) ? 1 : 0);
}

} // namespace ru::interp
