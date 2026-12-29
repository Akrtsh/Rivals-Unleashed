// SPDX-License-Identifier: MIT
#include "frostbite/EntityModelAndDecalFix.h"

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
#include <cstdint>

namespace ru::frostbite {
namespace {

// ============================================================================
// 4. DeferredMemberCreator (0x140271930), DeferredMemberDestroyer
//    (0x140271A30 / chunk1 0x140271A4C), and ClientStaticModelGroupEntity onEvent
//    (0x14026CF80) / onPropertyChanged (0x140271C80) capacity guards.
//    - DeferredMemberDestroyer::flushEntity (0x14026D6C0):
//      Only reached via ClientStaticModelGroupEntity::flushDeferredDestroy (0x14026FE50)
//      when EntityManager::m_isFlushingAll (+0x2C) is set by EntityManager::shutdown
//      (0x140219040), which loops synchronously until all queued entities clear bit 0x100
//      and are freed. During live driving m_isFlushingAll == 0, so flushEntity stays
//      synchronous on level unload to avoid dangling entity teardown.
//    - Shared cross-updater frame budget & overshoot amortization across Creator +
//      Destroyer prevents both queues from stacking two multi-ms single-item overshoots
//      on the same sublevel-crossing frame (capped <= 2 deferred frames for guaranteed
//      forward progress; uncapped during loading windows and <= 60 FPS vanilla parity).
//    - Capacity guards on onEvent (0x14026D052) and onPropertyChanged (0x140271D10)
//      prevent infinite loops when memberIdx >= m_members.capacity().
// ============================================================================
constexpr uintptr_t kAddrDestrCreatorBegin          = 0x140271930ULL;
constexpr uintptr_t kAddrDestrCreatorEnd            = 0x140271A27ULL;
constexpr uintptr_t kAddrDestrCreatorBudgetSite     = 0x140271960ULL;
constexpr uintptr_t kAddrDestrDestroyerEntry        = 0x140271A30ULL;
constexpr uintptr_t kAddrDestrDestroyerEntryEnd     = 0x140271A4CULL;
constexpr uintptr_t kAddrDestrDestroyerBegin        = 0x140271A4CULL;
constexpr uintptr_t kAddrDestrDestroyerEnd          = 0x140271B4AULL;
constexpr uintptr_t kAddrDestrDestroyerBudgetSite   = 0x140271A79ULL;

constexpr uintptr_t kAddrStaticModelOnEventBegin    = 0x14026CF80ULL;
constexpr uintptr_t kAddrStaticModelOnEventEnd      = 0x14026D4CDULL;
constexpr uintptr_t kAddrStaticModelOnEventLoop     = 0x14026D052ULL;
constexpr uintptr_t kAddrStaticModelOnEventExit     = 0x14026D4A6ULL;

constexpr uintptr_t kAddrStaticModelOnPropBegin     = 0x140271C80ULL;
constexpr uintptr_t kAddrStaticModelOnPropEnd       = 0x140271DB1ULL;
constexpr uintptr_t kAddrStaticModelOnPropLoop      = 0x140271D10ULL;
constexpr uintptr_t kAddrStaticModelOnPropExit      = 0x140271D98ULL;

constexpr uintptr_t kOffStaticModelMembersBegin     = 0x0118ULL;
constexpr uintptr_t kOffStaticModelMembersEnd       = 0x0120ULL;
constexpr uintptr_t kOffStaticModelMembersCap       = 0x0128ULL;
constexpr uintptr_t kStrideStaticModelMember        = 0x0128ULL;

constexpr uint8_t kSigDestrCreatorPrologue[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
    0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
};
constexpr uint8_t kSigDestrDestroyerPrologue[16] = {
    0x40, 0x55, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41,
    0x38, 0x48, 0x8B, 0xE9, 0x83, 0xF8, 0x01, 0x7D,
};
constexpr uint8_t kSigDestrCreatorBudget[8] = {
    0xF3, 0x0F, 0x10, 0x0D, 0xF0, 0x1E, 0x19, 0x01, // movss xmm1, [0x141403858]
};
constexpr uint8_t kSigDestrDestroyerBudget[8] = {
    0xF3, 0x0F, 0x10, 0x0D, 0xD7, 0x1D, 0x19, 0x01, // movss xmm1, [0x141403858]
};
constexpr uint8_t kSigStaticModelOnEventLoop[8] = {
    0x49, 0x8B, 0xCF, 0xE8, 0x66, 0xF0, 0xFF, 0xFF, // mov rcx, r15; call createNextDeferredMember
};
constexpr uint8_t kSigStaticModelOnEventExit[12] = {
    0x48, 0x8B, 0x4D, 0x00, 0x48, 0x33, 0xCC, 0xE8, 0xEE, 0xE0, 0xA9, 0x00,
};
constexpr uint8_t kSigStaticModelOnPropLoop[8] = {
    0x48, 0x8B, 0xCF, 0xE8, 0xA8, 0xA3, 0xFF, 0xFF, // mov rcx, rdi; call createNextDeferredMember
};
constexpr uint8_t kSigStaticModelOnPropExit[15] = {
    0x48, 0x8B, 0x5C, 0x24, 0x40, 0x48, 0x8B, 0x6C,
    0x24, 0x48, 0x48, 0x8B, 0x74, 0x24, 0x50,
};

constexpr uint32_t kMaxDeferredStarveFrames = 2u;

ru::NoDestruct<SafetyHookInline> g_destrCreatorUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_destrDestroyerUpdateHook{};
ru::NoDestruct<SafetyHookMid>    g_destrCreatorBudgetHook{};
ru::NoDestruct<SafetyHookMid>    g_destrDestroyerBudgetHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelOnEventLoopHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelOnPropLoopHook{};
ru::NoDestruct<SafetyHookMid>    g_lightUnspawnGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_lensFlareUnspawnGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelGroupMeshGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_shaderParamsSlotGuardHook{};
ru::NoDestruct<SafetyHookMid>    g_effectPoolSlotGuardHook{};
ru::NoDestruct<SafetyHookInline> g_dynModelOnTransformHook{};
ru::NoDestruct<SafetyHookMid>    g_staticModelScaleFlagHook{};
std::atomic<uint32_t>            g_activeVfxMiscCalls{0u};
std::atomic<bool>                g_meshModelSetTransformVerified{false};

// 5. ClientDynamicModelEntity::onTransformChanged omits MeshModel::setTransform,
// and ClientStaticModelEntity::ctor omits abs() when checking scale != 1.0f.
constexpr uintptr_t kAddrMeshModelSetTransformBegin = 0x1402A98C0ULL;
constexpr uintptr_t kAddrMeshModelSetTransformEnd   = 0x1402A98F2ULL;
constexpr uint8_t   kSigMeshModelSetTransform[12]   = {
    0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0xC2, 0x0F, 0xB7, 0x51, 0x30, 0xB8,
};
using MeshModelSetTransformFn = void(__fastcall*)(void* meshModel, const void* linearTransform, float scale);

constexpr uintptr_t kAddrDynModelOnTransformBegin   = 0x140274730ULL;
constexpr uintptr_t kAddrDynModelOnTransformEnd     = 0x140274807ULL;
constexpr uint8_t   kSigDynModelOnTransform[16]     = {
    0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x08, 0x49,
    0x89, 0x73, 0x10, 0x57, 0x48, 0x81, 0xEC, 0xA0,
};

constexpr uintptr_t kAddrStaticModelCtorBegin       = 0x140266D50ULL;
constexpr uintptr_t kAddrStaticModelCtorEnd         = 0x1402670BDULL;
constexpr uintptr_t kAddrStaticModelScaleSite       = 0x140266DAEULL;
constexpr uint8_t   kSigStaticModelScale[12]        = {
    0x0F, 0x2F, 0x05, 0xCF, 0x6E, 0x16, 0x01, 0x76, 0x07, 0x81, 0x4B, 0x18,
};

// 6. ShaderParamsComponentCreator::create 16-slot overflow & NULL guard,
// and EffectManager::getOrCreatePoolSlot empty-pool NULL guard.
constexpr uintptr_t kAddrShaderParamsBegin        = 0x14031E1F0ULL;
constexpr uintptr_t kAddrShaderParamsEnd          = 0x14031E36FULL;
constexpr uintptr_t kAddrShaderParamsSite         = 0x14031E311ULL;
constexpr uintptr_t kAddrShaderParamsSkip         = 0x14031E32BULL;
constexpr uint8_t   kSigShaderParams[14]          = {
    0x8B, 0x87, 0x00, 0x02, 0x00, 0x00,
    0x4C, 0x89, 0xBC, 0xC7, 0x60, 0x01, 0x00, 0x00,
};

constexpr uintptr_t kAddrEffectPoolBegin          = 0x140320380ULL;
constexpr uintptr_t kAddrEffectPoolEnd            = 0x140320B65ULL;
constexpr uintptr_t kAddrEffectPoolSite           = 0x140320A8FULL;
constexpr uintptr_t kAddrEffectPoolSkip           = 0x140320B39ULL;
constexpr uint8_t   kSigEffectPool[8]             = {
    0x48, 0x8B, 0x37, 0x48, 0x85, 0xF6, 0x74, 0x26,
};

// Guard unchecked NULL / expired weak-pointer dereferences during light/flare unspawn and StaticModelGroup teardown.
constexpr uintptr_t kAddrLightUnspawnBegin        = 0x140336000ULL;
constexpr uintptr_t kAddrLightUnspawnEnd          = 0x140336049ULL;
constexpr uintptr_t kAddrLightUnspawnDeref        = 0x140336023ULL;
constexpr uintptr_t kAddrLightUnspawnSkip         = 0x14033602CULL;
constexpr uint8_t   kSigLightUnspawnDeref[9]      = {
    0x48, 0x8B, 0x51, 0x20, 0xE8, 0xE4, 0x63, 0xEE, 0xFF, // mov rdx, [rcx+0x20]; call 0x14021c410
};

constexpr uintptr_t kAddrLensFlareUnspawnBegin    = 0x140335FB0ULL;
constexpr uintptr_t kAddrLensFlareUnspawnEnd      = 0x140335FF9ULL;
constexpr uintptr_t kAddrLensFlareUnspawnDeref    = 0x140335FD3ULL;
constexpr uintptr_t kAddrLensFlareUnspawnSkip     = 0x140335FDCULL;
constexpr uint8_t   kSigLensFlareUnspawnDeref[9]  = {
    0x48, 0x8B, 0x51, 0x20, 0xE8, 0x34, 0x64, 0xEE, 0xFF, // mov rdx, [rcx+0x20]; call 0x14021c410
};

constexpr uintptr_t kAddrSmGroupDestroyBegin      = 0x14026C2D0ULL;
constexpr uintptr_t kAddrSmGroupDestroyEnd        = 0x14026C62DULL;
constexpr uintptr_t kAddrSmGroupMeshDeref         = 0x14026C4DDULL;
constexpr uintptr_t kAddrSmGroupMeshSkip          = 0x14026C513ULL;
constexpr uint8_t   kSigSmGroupMeshDeref[13]      = {
    0x49, 0x8B, 0x47, 0x18, 0x48, 0x8B, 0x48, 0x48,
    0x48, 0x8B, 0x01, 0xFF, 0x10,
};

// 7. DecalManager::flushDeferredDestroys (0x1405B2C10..0x1405B2D41) performs O(N^2)
// sorted-vector memmove erases under exclusive SRWLOCK. Replace with O(N + D log D) sort + compaction.
constexpr uintptr_t kAddrDecalFlushBegin          = 0x1405B2C10ULL;
constexpr uintptr_t kAddrDecalFlushEnd            = 0x1405B2D41ULL;
constexpr uintptr_t kAddrDecalLockExcl            = 0x140131200ULL;
constexpr uintptr_t kAddrDecalLockExclEnd         = 0x140131222ULL;
constexpr uintptr_t kAddrDecalUnlockExcl          = 0x140131460ULL;
constexpr uintptr_t kAddrDecalUnlockExclEnd       = 0x140131482ULL;
constexpr uintptr_t kAddrDecalBucketDtor          = 0x14059A870ULL;
constexpr uintptr_t kAddrDecalBucketDtorEnd       = 0x14059A97FULL;
constexpr uintptr_t kAddrDecalArenaFree           = kAddrMemoryArenaFree;
std::atomic<bool> g_installed{false};
constexpr uint8_t   kSigDecalFlushProlog[16]      = {
    0x41, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
};
ru::NoDestruct<SafetyHookInline> g_decalFlushHook{};

void __fastcall Hooked_DecalFlushDeferredDestroys(uintptr_t self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (!self || !seh::IsPlausibleUserPtr(self)) {
        return;
    }
    using LockFn   = void(__fastcall*)(void*, void*);
    using UnlockFn = void(__fastcall*)(void*);
    using DtorFn   = void(__fastcall*)(uintptr_t);
    using FreeFn   = void(__fastcall*)(uintptr_t, uintptr_t);

    alignas(16) uint8_t lockGuard[16]{};
    reinterpret_cast<LockFn>(kAddrDecalLockExcl)(lockGuard, reinterpret_cast<void*>(self + 0x100ULL));

    auto* deferredBegin = *reinterpret_cast<uintptr_t**>(self + 0xD8ULL);
    auto* deferredEnd   = *reinterpret_cast<uintptr_t**>(self + 0xE0ULL);
    if (deferredBegin != nullptr && deferredEnd > deferredBegin) {
        const size_t deferredCount = static_cast<size_t>(deferredEnd - deferredBegin);
        std::sort(deferredBegin, deferredEnd);

        auto* activeBegin = *reinterpret_cast<uintptr_t**>(self + 0xB0ULL);
        auto* activeEnd   = *reinterpret_cast<uintptr_t**>(self + 0xB8ULL);
        if (activeBegin != nullptr && activeEnd > activeBegin) {
            auto* writePtr = activeBegin;
            auto* readPtr  = activeBegin;
            auto* defPtr   = deferredBegin;
            while (readPtr < activeEnd) {
                while (defPtr < deferredEnd && *defPtr < *readPtr) {
                    ++defPtr;
                }
                if (defPtr < deferredEnd && *defPtr == *readPtr) {
                    ++defPtr;
                } else {
                    *writePtr++ = *readPtr;
                }
                ++readPtr;
            }
            *reinterpret_cast<uintptr_t**>(self + 0xB8ULL) = writePtr;
        }

        const uintptr_t arena = *reinterpret_cast<const uintptr_t*>(self + 0x58ULL);
        for (size_t i = 0u; i < deferredCount; ++i) {
            const uintptr_t obj = deferredBegin[i];
            if (obj != 0u) {
                reinterpret_cast<DtorFn>(kAddrDecalBucketDtor)(obj);
                reinterpret_cast<FreeFn>(kAddrDecalArenaFree)(arena, obj);
            }
        }
        *reinterpret_cast<uintptr_t**>(self + 0xE0ULL) = deferredBegin;
    }

    reinterpret_cast<UnlockFn>(kAddrDecalUnlockExcl)(lockGuard);
}

void OnLightUnspawnDerefGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (ctx.rcx == 0u || !seh::IsPlausibleUserPtr(ctx.rcx)) {
        ctx.rip = kAddrLightUnspawnSkip;
    }
}

void OnLensFlareUnspawnDerefGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (ctx.rcx == 0u || !seh::IsPlausibleUserPtr(ctx.rcx)) {
        ctx.rip = kAddrLensFlareUnspawnSkip;
    }
}

void OnSmGroupMeshDerefGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    uintptr_t data = 0u;
    uintptr_t mesh = 0u;
    if (!seh::SafeReadPtr(ctx.r15 + 0x18ULL, data) || data == 0u ||
        !seh::SafeReadPtr(data + 0x48ULL, mesh) || mesh == 0u) {
        ctx.rip = kAddrSmGroupMeshSkip;
    }
}

void OnShaderParamsSlotGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    uint32_t count = 0u;
    if (!seh::IsPlausibleUserPtr(ctx.rdi) ||
        !seh::SafeReadU32(ctx.rdi + 0x200ULL, count) ||
        count >= 16u) {
        ctx.rip = kAddrShaderParamsSkip;
    }
}

void OnEffectPoolSlotGuardMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (ctx.rdi == 0u || !seh::IsPlausibleUserPtr(ctx.rdi)) {
        ctx.rip = kAddrEffectPoolSkip;
    }
}

uintptr_t ReadEntityCurrentWorldTransformPtr(uintptr_t entityAddr) noexcept {
    // Match ClientStaticModelEntity::onTransformChanged (0x140274847..0x14027486F) and
    // ClientDynamicModelEntity::getTransform (0x14044DB10..0x14044DB2D):
    // world LinearTransform lives in m_transformSpace ([entity+0x38]) at
    // ((idxA * 4 + 1 + idx9) << 4), whereas rdx passed to onTransformChanged is oldTransform.
    uintptr_t transformSpace = 0u;
    uint8_t   idx9           = 0u;
    uint8_t   idxA           = 0u;
    if (!seh::SafeReadPtr(entityAddr + 0x38ULL, transformSpace) ||
        !seh::IsPlausibleUserPtr(transformSpace) ||
        !seh::SafeReadU8(transformSpace + 0x09ULL, idx9) ||
        !seh::SafeReadU8(transformSpace + 0x0AULL, idxA)) {
        return 0u;
    }
    const uintptr_t offset =
        (static_cast<uintptr_t>(idxA) * 4ULL + 1ULL + static_cast<uintptr_t>(idx9)) << 4;
    const uintptr_t worldXformPtr = transformSpace + offset;
    return seh::IsPlausibleUserPtr(worldXformPtr) ? worldXformPtr : 0u;
}

void __fastcall Hooked_DynModelOnTransformChanged(void* self, const void* oldTransform, uint8_t flag) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (*g_dynModelOnTransformHook) {
        g_dynModelOnTransformHook->call<void>(self, oldTransform, flag);
    }
    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(self);
    if (!g_meshModelSetTransformVerified.load(std::memory_order_acquire) ||
        !seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }
    uintptr_t meshModel = 0u;
    const uintptr_t curWorldXform = ReadEntityCurrentWorldTransformPtr(selfAddr);
    if (curWorldXform != 0u &&
        seh::SafeReadPtr(selfAddr + 0xA0ULL, meshModel) &&
        seh::IsPlausibleUserPtr(meshModel)) {
        reinterpret_cast<MeshModelSetTransformFn>(kAddrMeshModelSetTransformBegin)(
            reinterpret_cast<void*>(meshModel), reinterpret_cast<const void*>(curWorldXform), 1.0f);
    }
}

void OnStaticModelScaleFlagMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    ctx.xmm0.f32[0] = std::fabs(ctx.xmm0.f32[0]);
}

// Main-thread-only shared pacing state across DeferredMemberCreator & DeferredMemberDestroyer.
double   g_deferredQpcToMs            = 0.0;
double   g_lastDeferredUpdateMs       = 0.0;
uint64_t g_lastDeferredFrameSeq       = 0ULL;
uint64_t g_lastCreatorFrameSeq        = 0ULL;
float    g_deferredFrameSpentMs       = 0.0f;
float    g_deferredOvershootDebtMs    = 0.0f;
uint32_t g_creatorStarveFrames        = 0u;
uint32_t g_destroyerStarveFrames      = 0u;
bool     g_creatorWasEmptyLastFrame   = true;
float    g_nextCreatorBudgetTenthMs   = 30.0f;
float    g_nextDestroyerBudgetTenthMs = 50.0f;


double QueryNowMs() noexcept {
    if (g_deferredQpcToMs <= 0.0) {
        return 0.0;
    }
    return static_cast<double>(ru::time::NowQpc()) * g_deferredQpcToMs;
}

bool CanStaticModelGrowToMember(uintptr_t entityAddr, uint32_t memberIdx) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    uintptr_t vecBeg = 0u;
    uintptr_t vecEnd = 0u;
    uintptr_t vecCap = 0u;
    if (!ru::seh::SafeReadPtr(entityAddr + kOffStaticModelMembersBegin, vecBeg) ||
        !ru::seh::SafeReadPtr(entityAddr + kOffStaticModelMembersEnd, vecEnd) ||
        !ru::seh::SafeReadPtr(entityAddr + kOffStaticModelMembersCap, vecCap) ||
        vecEnd < vecBeg ||
        vecCap < vecEnd) {
        return false;
    }
    const size_t size = (vecEnd - vecBeg) / kStrideStaticModelMember;
    const size_t cap  = (vecCap - vecBeg) / kStrideStaticModelMember;
    return (static_cast<size_t>(memberIdx) < cap) && (size < cap);
}

void OnStaticModelOnEventLoopMid(SafetyHookContext& ctx) noexcept {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const uint32_t memberIdx = static_cast<uint32_t>(ctx.rbx & 0xFFFFFFFFULL);
    if (!CanStaticModelGrowToMember(ctx.r15, memberIdx)) {
        ctx.rip = kAddrStaticModelOnEventExit;
    }
}

void OnStaticModelOnPropLoopMid(SafetyHookContext& ctx) noexcept {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    const uint32_t memberIdx = static_cast<uint32_t>(ctx.rbp & 0xFFFFFFFFULL);
    if (!CanStaticModelGrowToMember(ctx.rdi, memberIdx)) {
        ctx.rip = kAddrStaticModelOnPropExit;
    }
}

bool HasDeferredQueueItems(void* updaterPtr) noexcept {
    const auto base = reinterpret_cast<uintptr_t>(updaterPtr);
    if (!ru::seh::IsPlausibleUserPtr(base)) {
        return false;
    }
    uintptr_t headNext = 0u;
    if (!ru::seh::SafeReadPtr(base + 0x18ULL, headNext)) {
        return false;
    }
    return headNext != (base + 0x18ULL);
}

void RunPacedDeferredUpdater(
    void* self,
    const void* info,
    SafetyHookInline& hook,
    bool isCreator) noexcept {
    const float frameMs = ru::state::GetSmoothedFrameDelta() * 1000.0f;
    const bool loadingOrVanillaCadence =
        !ru::state::IsGameplaySimActive() ||
        ru::state::IsLoadingBurstWindowActive() ||
        !std::isfinite(frameMs) ||
        frameMs <= 0.0f ||
        frameMs >= 16.0f ||
        g_deferredQpcToMs <= 0.0;

    if (loadingOrVanillaCadence) {
        g_deferredOvershootDebtMs    = 0.0f;
        g_deferredFrameSpentMs       = 0.0f;
        g_lastDeferredFrameSeq       = ru::state::GetMainFrameSequence();
        g_lastCreatorFrameSeq        = g_lastDeferredFrameSeq;
        g_lastDeferredUpdateMs       = 0.0;
        g_creatorStarveFrames        = 0u;
        g_destroyerStarveFrames      = 0u;
        g_creatorWasEmptyLastFrame   = true;
        g_nextCreatorBudgetTenthMs   = 30.0f;
        g_nextDestroyerBudgetTenthMs = 50.0f;
        if (hook) {
            hook.call<void>(self, info);
        }
        return;
    }

    const float combinedMs = (std::clamp)(frameMs * 0.20f, 0.8f, 3.0f);
    const uint64_t curFrameSeq = ru::state::GetMainFrameSequence();
    if (isCreator && curFrameSeq != 0ULL) {
        if (g_lastCreatorFrameSeq != 0ULL && curFrameSeq > g_lastCreatorFrameSeq + 1ULL) {
            g_creatorWasEmptyLastFrame = true;
        }
        g_lastCreatorFrameSeq = curFrameSeq;
    }
    const double nowMs = QueryNowMs();
    if (curFrameSeq != 0ULL) {
        if (g_lastDeferredFrameSeq == 0ULL || curFrameSeq > g_lastDeferredFrameSeq) {
            const uint64_t framesElapsed = (g_lastDeferredFrameSeq == 0ULL)
                ? 4ULL
                : (std::min<uint64_t>)(curFrameSeq - g_lastDeferredFrameSeq, 4ULL);
            g_deferredOvershootDebtMs = (std::max)(
                0.0f,
                g_deferredOvershootDebtMs - combinedMs * static_cast<float>(framesElapsed));
            g_deferredFrameSpentMs = 0.0f;
            g_lastDeferredFrameSeq = curFrameSeq;
        }
    } else if (g_lastDeferredUpdateMs <= 0.0 ||
               nowMs < g_lastDeferredUpdateMs ||
               (nowMs - g_lastDeferredUpdateMs) > static_cast<double>(frameMs) * 0.55) {
        const float framesElapsed = (g_lastDeferredUpdateMs <= 0.0 || nowMs < g_lastDeferredUpdateMs)
            ? 4.0f
            : (std::clamp)(static_cast<float>((nowMs - g_lastDeferredUpdateMs) / static_cast<double>(frameMs)), 1.0f, 4.0f);
        g_deferredOvershootDebtMs = (std::max)(0.0f, g_deferredOvershootDebtMs - combinedMs * framesElapsed);
        g_deferredFrameSpentMs    = 0.0f;
    }

    if (!HasDeferredQueueItems(self)) {
        if (isCreator) {
            g_creatorWasEmptyLastFrame = true;
        }
        g_lastDeferredUpdateMs = nowMs;
        if (hook) {
            hook.call<void>(self, info);
        }
        return;
    }

    if (isCreator && g_creatorWasEmptyLastFrame) {
        // Mirror vanilla DeferredMemberDestroyer's 1-frame initial delay so a freshly
        // populated batch does not stack onto the SubLevel mount frame.
        g_creatorWasEmptyLastFrame = false;
        g_lastDeferredUpdateMs = nowMs;
        return;
    }

    if (!isCreator) {
        // Respect vanilla DeferredMemberDestroyer's initial 1-frame delay counter (+0x38 < 1).
        int32_t delayCounter = 0;
        if (ru::seh::SafeReadI32(reinterpret_cast<uintptr_t>(self) + 0x38ULL, delayCounter) &&
            delayCounter < 1) {
            g_lastDeferredUpdateMs = nowMs;
            if (hook) {
                hook.call<void>(self, info);
            }
            return;
        }
    }

    uint32_t& starveFrames = isCreator ? g_creatorStarveFrames : g_destroyerStarveFrames;
    const float remainingMs = combinedMs - g_deferredFrameSpentMs - g_deferredOvershootDebtMs;
    if (remainingMs <= 0.15f && starveFrames < kMaxDeferredStarveFrames) {
        ++starveFrames;
        g_lastDeferredUpdateMs = nowMs;
        return;
    }

    starveFrames = 0u;
    const float maxSliceMs = isCreator ? 1.5f : 2.0f;
    const float sliceMs    = (std::clamp)(remainingMs, 0.4f, maxSliceMs);
    if (isCreator) {
        g_nextCreatorBudgetTenthMs = sliceMs * 10.0f;
    } else {
        g_nextDestroyerBudgetTenthMs = sliceMs * 10.0f;
    }

    const double t0 = QueryNowMs();
    if (hook) {
        hook.call<void>(self, info);
    }
    const double t1        = QueryNowMs();
    const float  elapsedMs = (t1 > t0) ? static_cast<float>(t1 - t0) : 0.0f;
    g_lastDeferredUpdateMs = t1;
    if (isCreator && !HasDeferredQueueItems(self)) {
        g_creatorWasEmptyLastFrame = true;
    }

    g_deferredFrameSpentMs += elapsedMs;
    if (elapsedMs > sliceMs) {
        const float overshoot = elapsedMs - sliceMs;
        g_deferredOvershootDebtMs = (std::min)(g_deferredOvershootDebtMs + overshoot, combinedMs * 2.0f);
    }
}

void __fastcall Hooked_DeferredMemberCreatorUpdate(void* self, const void* info) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    RunPacedDeferredUpdater(self, info, *g_destrCreatorUpdateHook, true);
}

void __fastcall Hooked_DeferredMemberDestroyerUpdate(void* self, const void* info) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    RunPacedDeferredUpdater(self, info, *g_destrDestroyerUpdateHook, false);
}

void OnDestrCreatorBudgetMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (std::isfinite(g_nextCreatorBudgetTenthMs) && g_nextCreatorBudgetTenthMs > 0.0f) {
        ctx.xmm0.f32[0] = (std::clamp)(g_nextCreatorBudgetTenthMs, 4.0f, 30.0f);
    }
}

void OnDestrDestroyerBudgetMid(SafetyHookContext& ctx) {
    hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVfxMiscCalls);
    if (std::isfinite(g_nextDestroyerBudgetTenthMs) && g_nextDestroyerBudgetTenthMs > 0.0f) {
        ctx.xmm0.f32[0] = (std::clamp)(g_nextDestroyerBudgetTenthMs, 4.0f, 50.0f);
    }
}

} // namespace

void InstallEntityModelAndDecalFix() noexcept {
    if (!mem::IsMainExecutableRivalsX64() || g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // 4. Shared DeferredMemberCreator/Destroyer pacing + capacity loop guards
    g_deferredQpcToMs = 1000.0 / static_cast<double>(ru::time::QpcFreq());
    g_lastDeferredUpdateMs       = 0.0;
    g_lastDeferredFrameSeq       = 0ULL;
    g_lastCreatorFrameSeq        = 0ULL;
    g_deferredFrameSpentMs       = 0.0f;
    g_deferredOvershootDebtMs    = 0.0f;
    g_creatorStarveFrames        = 0u;
    g_destroyerStarveFrames      = 0u;
    g_creatorWasEmptyLastFrame   = true;
    g_nextCreatorBudgetTenthMs   = 30.0f;
    g_nextDestroyerBudgetTenthMs = 50.0f;

    bool destrCreateOk  = false;
    bool destrDestroyOk = false;
    bool memberLoopGuardOk = false;
    {
        ru::hooks::HookTransaction txDc;
        txDc.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txDc.AddInlineVerified(g_destrCreatorUpdateHook, kAddrDestrCreatorBegin, kAddrDestrCreatorEnd, kSigDestrCreatorPrologue, sizeof(kSigDestrCreatorPrologue), reinterpret_cast<void*>(&Hooked_DeferredMemberCreatorUpdate), "DeferredMemberCreator::update(pace)", true) &&
            txDc.AddMidInFunctionVerified(g_destrCreatorBudgetHook, kAddrDestrCreatorBudgetSite, kAddrDestrCreatorBegin, kAddrDestrCreatorEnd, kSigDestrCreatorBudget, sizeof(kSigDestrCreatorBudget), &OnDestrCreatorBudgetMid, "DeferredMemberCreator::update(budget)")) {
            txDc.Commit();
            destrCreateOk = true;
        }
    }
    {
        ru::hooks::HookTransaction txDd;
        txDd.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (txDd.AddInlineVerified(g_destrDestroyerUpdateHook, kAddrDestrDestroyerEntry, kAddrDestrDestroyerEntryEnd, kSigDestrDestroyerPrologue, sizeof(kSigDestrDestroyerPrologue), reinterpret_cast<void*>(&Hooked_DeferredMemberDestroyerUpdate), "DeferredMemberDestroyer::update(pace)", true) &&
            txDd.AddMidInFunctionVerified(g_destrDestroyerBudgetHook, kAddrDestrDestroyerBudgetSite, kAddrDestrDestroyerBegin, kAddrDestrDestroyerEnd, kSigDestrDestroyerBudget, sizeof(kSigDestrDestroyerBudget), &OnDestrDestroyerBudgetMid, "DeferredMemberDestroyer::update(budget)")) {
            txDd.Commit();
            destrDestroyOk = true;
        }
    }

    const ru::hooks::VerifyTargetSpec kLoopExitVerify[] = {
        {kAddrStaticModelOnEventExit, 0u, 0u, kSigStaticModelOnEventExit, sizeof(kSigStaticModelOnEventExit), "ClientStaticModelGroupEntity::onEvent(exit)"},
        {kAddrStaticModelOnPropExit,  0u, 0u, kSigStaticModelOnPropExit,  sizeof(kSigStaticModelOnPropExit),  "ClientStaticModelGroupEntity::onPropertyChanged(exit)"},
    };
    if (hooks::VerifyTargetTable(kLoopExitVerify, std::size(kLoopExitVerify))) {
        ru::hooks::HookTransaction txLoop;
        txLoop.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        const hooks::MidHookSpec kLoopHooks[] = {
            {&g_staticModelOnEventLoopHook, kAddrStaticModelOnEventLoop, kAddrStaticModelOnEventBegin, kAddrStaticModelOnEventEnd, kSigStaticModelOnEventLoop, sizeof(kSigStaticModelOnEventLoop), &OnStaticModelOnEventLoopMid, "ClientStaticModelGroupEntity::onEvent(capGuard)"},
            {&g_staticModelOnPropLoopHook,  kAddrStaticModelOnPropLoop,  kAddrStaticModelOnPropBegin,  kAddrStaticModelOnPropEnd,  kSigStaticModelOnPropLoop,  sizeof(kSigStaticModelOnPropLoop),  &OnStaticModelOnPropLoopMid,  "ClientStaticModelGroupEntity::onPropertyChanged(capGuard)"},
        };
        if (txLoop.AddMidTable(kLoopHooks, std::size(kLoopHooks))) {
            txLoop.Commit();
            memberLoopGuardOk = true;
        }
    }

    log::Debug("EntityModelAndDecalFix: DeferredMember pacing installed (destrCreate=%d, destrDestroy=%d, memberCapGuards=%d).",
               destrCreateOk ? 1 : 0, destrDestroyOk ? 1 : 0, memberLoopGuardOk ? 1 : 0);

    // Guard NULL / expired weak-pointer dereferences on light/flare unspawn and StaticModelGroup teardown.
    auto installMidGuard = [](
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t site,
        uintptr_t begin,
        uintptr_t end,
        const uint8_t* sig,
        size_t sigLen,
        safetyhook::MidHookFn fn,
        const char* label) -> bool {
        if (!hooks::VerifyFunctionPdataContaining(site, begin, end, label, true)) {
            return false;
        }
        hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (tx.AddMidVerified(slot, site, sig, sigLen, fn, label)) {
            tx.Commit();
            return true;
        }
        return false;
    };
    const bool okLight = installMidGuard(
        g_lightUnspawnGuardHook, kAddrLightUnspawnDeref, kAddrLightUnspawnBegin, kAddrLightUnspawnEnd,
        kSigLightUnspawnDeref, sizeof(kSigLightUnspawnDeref), &OnLightUnspawnDerefGuardMid, "ClientLightComponent::onUnspawn(NullGuard)");
    const bool okFlare = installMidGuard(
        g_lensFlareUnspawnGuardHook, kAddrLensFlareUnspawnDeref, kAddrLensFlareUnspawnBegin, kAddrLensFlareUnspawnEnd,
        kSigLensFlareUnspawnDeref, sizeof(kSigLensFlareUnspawnDeref), &OnLensFlareUnspawnDerefGuardMid, "ClientLensFlareComponent::onUnspawn(NullGuard)");
    const bool okSmGrp = installMidGuard(
        g_staticModelGroupMeshGuardHook, kAddrSmGroupMeshDeref, kAddrSmGroupDestroyBegin, kAddrSmGroupDestroyEnd,
        kSigSmGroupMeshDeref, sizeof(kSigSmGroupMeshDeref), &OnSmGroupMeshDerefGuardMid, "ClientStaticModelGroupMember::destroyRenderInstances(NullGuard)");
    log::Debug("RendererParticleFix: unspawn NULL guards installed (light=%d, flare=%d, smGroup=%d).",
              okLight ? 1 : 0, okFlare ? 1 : 0, okSmGrp ? 1 : 0);

    // Guard ShaderParamsComponentCreator::create 16-slot overflow and EffectManager empty pool.
    const bool okShaderParams = installMidGuard(
        g_shaderParamsSlotGuardHook, kAddrShaderParamsSite, kAddrShaderParamsBegin, kAddrShaderParamsEnd,
        kSigShaderParams, sizeof(kSigShaderParams), &OnShaderParamsSlotGuardMid, "ShaderParamsComponentCreator::create(SlotGuard)");
    const bool okEffectPool = installMidGuard(
        g_effectPoolSlotGuardHook, kAddrEffectPoolSite, kAddrEffectPoolBegin, kAddrEffectPoolEnd,
        kSigEffectPool, sizeof(kSigEffectPool), &OnEffectPoolSlotGuardMid, "EffectManager::getOrCreatePoolSlot(EmptyGuard)");
    log::Debug("RendererParticleFix: pool guards installed (shaderParams=%d, effectPool=%d).",
              okShaderParams ? 1 : 0, okEffectPool ? 1 : 0);

    // Sync MeshModel transform on ClientDynamicModelEntity::onTransformChanged and
    // apply fabs() on ClientStaticModelEntity::ctor scale-deviation flag check.
    const bool setXformOk = hooks::VerifyFunctionPdataAndPrologue(
        kAddrMeshModelSetTransformBegin, kAddrMeshModelSetTransformEnd,
        kSigMeshModelSetTransform, sizeof(kSigMeshModelSetTransform),
        "MeshModel::setTransform");
    g_meshModelSetTransformVerified.store(setXformOk, std::memory_order_release);

    bool dynModelOk = false;
    if (setXformOk &&
        hooks::VerifyFunctionPdataAndPrologue(
            kAddrDynModelOnTransformBegin, kAddrDynModelOnTransformEnd,
            kSigDynModelOnTransform, sizeof(kSigDynModelOnTransform),
            "ClientDynamicModelEntity::onTransformChanged")) {
        hooks::HookTransaction dynTx;
        dynTx.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (dynTx.AddInlineVerified(
                g_dynModelOnTransformHook,
                kAddrDynModelOnTransformBegin,
                kAddrDynModelOnTransformEnd,
                kSigDynModelOnTransform,
                sizeof(kSigDynModelOnTransform),
                reinterpret_cast<void*>(&Hooked_DynModelOnTransformChanged),
                "ClientDynamicModelEntity::onTransformChanged(SyncMesh)",
                true)) {
            dynTx.Commit();
            dynModelOk = true;
        }
    }

    const bool staticScaleOk = installMidGuard(
        g_staticModelScaleFlagHook, kAddrStaticModelScaleSite, kAddrStaticModelCtorBegin, kAddrStaticModelCtorEnd,
        kSigStaticModelScale, sizeof(kSigStaticModelScale), &OnStaticModelScaleFlagMid, "ClientStaticModelEntity::ctor(AbsScale)");
    log::Debug("RendererParticleFix: model transform/scale fixes installed (dynModelSync=%d, staticScaleAbs=%d).",
              dynModelOk ? 1 : 0, staticScaleOk ? 1 : 0);

    // Replace O(N^2) DecalManager::flushDeferredDestroys erase loop with O(N + D log D) compaction.
    bool decalFlushOk = false;
    const bool decalHelpersOk =
        hooks::VerifyFunctionPdata(kAddrDecalLockExcl, kAddrDecalLockExclEnd, "SrwLockExclusiveGuard::ctor", true) &&
        hooks::VerifyFunctionPdata(kAddrDecalUnlockExcl, kAddrDecalUnlockExclEnd, "SrwLockExclusiveGuard::dtor", true) &&
        hooks::VerifyFunctionPdata(kAddrDecalBucketDtor, kAddrDecalBucketDtorEnd, "DecalBucket::dtor", true) &&
        mem::IsMemoryReadable(kAddrDecalArenaFree, 16u);
    if (decalHelpersOk &&
        hooks::VerifyFunctionPdataAndPrologue(
            kAddrDecalFlushBegin, kAddrDecalFlushEnd, kSigDecalFlushProlog, sizeof(kSigDecalFlushProlog),
            "DecalManager::flushDeferredDestroys")) {
        hooks::HookTransaction decalTx;
        decalTx.SetDrainCounter(&g_activeVfxMiscCalls, 200);
        if (decalTx.AddInlineVerified(
                g_decalFlushHook,
                kAddrDecalFlushBegin,
                kAddrDecalFlushEnd,
                kSigDecalFlushProlog,
                sizeof(kSigDecalFlushProlog),
                reinterpret_cast<void*>(&Hooked_DecalFlushDeferredDestroys),
                "DecalManager::flushDeferredDestroys(LinearCompact)",
                true)) {
            decalTx.Commit();
            decalFlushOk = true;
        }
    }
    log::Debug("RendererParticleFix: DecalManager::flushDeferredDestroys linear compaction installed=%d.",
              decalFlushOk ? 1 : 0);
}

} // namespace ru::frostbite
