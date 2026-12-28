// SPDX-License-Identifier: MIT
#include "frostbite/DelayEntityFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"
#include "core/ThreadSlotTable.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <iterator>
#include <type_traits>
#include <vector>

namespace ru::frostbite {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 DelayEntity / RandomDelayEntity addresses & vtables:
// - fb::DelayEntity vtable (0x141412550):
//   slot 0 (+0x00) = 0x14021B160 (getType), slot 7 (+0x38 @ 0x141412588) = 0x140222010 (onDestroy)
// - fb::RandomDelayEntity vtable (0x141412600):
//   slot 0 (+0x00) = 0x14021B2D0 (getType), slot 7 (+0x38 @ 0x141412638) = 0x140222040 (onDestroy)
// - fb::DelayEntityUpdater<fb::DelayEntity> vtable (0x141414680):
//   slot 0 (+0x00) = 0x140211390 (scalarDeletingDtor), slot 2 (+0x10 @ 0x141414690) = 0x140225A20 (update)
// - fb::DelayEntityUpdater<fb::RandomDelayEntity> vtable (0x141414730):
//   slot 0 (+0x00) = 0x140211390 (scalarDeletingDtor), slot 2 (+0x10 @ 0x141414740) = 0x140225BF0 (update)
// - fb::DelayEntity::removeDelayEvent: 0x140227F10..0x140227F8B
// - fb::DelayEntityUpdater<fb::DelayEntity>::remove: 0x140227E70..0x140227F08
// - fb::EntityBus::fireEvent: 0x14023CEE0..0x14023CF31 (first .pdata chunk)
// - Global realm updater arrays (indexed by entity->m_flags & 1: 0 = Client, 1 = Server):
//   0x141CF1810 = DelayEntityUpdater<DelayEntity>*[2]
//   0x141CF1820 = DelayEntityUpdater<RandomDelayEntity>*[2]
constexpr uintptr_t kVtableDelayEntity                 = 0x141412550ULL;
constexpr uintptr_t kVtableSlotDelayEntityOnDestroy    = 0x141412588ULL;
constexpr uintptr_t kExpectedDelayEntityGetType        = 0x14021B160ULL;
constexpr uintptr_t kAddrDelayEntityOnDestroy          = 0x140222010ULL;
constexpr uintptr_t kAddrDelayEntityOnDestroyEnd       = 0x140222036ULL;

constexpr uintptr_t kVtableRandomDelayEntity              = 0x141412600ULL;
constexpr uintptr_t kVtableSlotRandomDelayEntityOnDestroy = 0x141412638ULL;
constexpr uintptr_t kExpectedRandomDelayEntityGetType     = 0x14021B2D0ULL;
constexpr uintptr_t kAddrRandomDelayEntityOnDestroy       = 0x140222040ULL;
constexpr uintptr_t kAddrRandomDelayEntityOnDestroyEnd    = 0x14022205BULL;

constexpr uintptr_t kVtableDelayUpdater                = 0x141414680ULL;
constexpr uintptr_t kVtableSlotDelayUpdaterUpdate      = 0x141414690ULL;
constexpr uintptr_t kExpectedDelayUpdaterDtor          = 0x140211390ULL;
constexpr uintptr_t kAddrDelayUpdaterUpdate            = 0x140225A20ULL;
constexpr uintptr_t kAddrDelayUpdaterUpdateEnd         = 0x140225BEBULL;

constexpr uintptr_t kVtableRandomDelayUpdater           = 0x141414730ULL;
constexpr uintptr_t kVtableSlotRandomDelayUpdaterUpdate = 0x141414740ULL;
constexpr uintptr_t kAddrRandomDelayUpdaterUpdate       = 0x140225BF0ULL;
constexpr uintptr_t kAddrRandomDelayUpdaterUpdateEnd    = 0x140225DBBULL;

constexpr uintptr_t kAddrDelayRemoveEvent              = 0x140227F10ULL;
constexpr uintptr_t kAddrDelayRemoveEventEnd           = 0x140227F8BULL;
constexpr uintptr_t kAddrDelayUpdaterRemove            = 0x140227E70ULL;
constexpr uintptr_t kAddrDelayUpdaterRemoveEnd         = 0x140227F08ULL;
constexpr uintptr_t kAddrEntityBusFireEvent            = 0x14023CEE0ULL;
constexpr uintptr_t kAddrEntityBusFireEventEnd         = 0x14023CF31ULL;

constexpr uintptr_t kGlobalDelayUpdaters               = 0x141CF1810ULL; // [0]=Client, [1]=Server
constexpr uintptr_t kGlobalRandomDelayUpdaters         = 0x141CF1820ULL; // [0]=Client, [1]=Server

constexpr size_t    kOffEntityFlags                    = 0x18ULL;
constexpr size_t    kOffEntityBus                      = 0x20ULL;
constexpr size_t    kOffEntityData                     = 0x28ULL;
constexpr size_t    kOffDelayPendingCount              = 0x30ULL;
constexpr uint32_t  kEntityFlagPendingDestroy          = 0x0400U;

constexpr size_t    kOffBusParent                      = 0x08ULL;
constexpr size_t    kOffBusModeFlags                   = 0x14ULL;
constexpr size_t    kOffBusParentSource                = 0x18ULL;
constexpr size_t    kOffBusExpectedSource              = 0x20ULL;
constexpr size_t    kOffFullBusCacheDataFromBus        = 0x48ULL; // FullEntityBus+0x50 == (EntityBus - 0x08) + 0x50

constexpr size_t    kOffUpdaterVecBegin                = 0x18ULL;
constexpr size_t    kOffUpdaterVecEnd                  = 0x20ULL;
constexpr size_t    kOffUpdateInfoDeltaTime            = 0x08ULL;
constexpr size_t    kOffEventId                        = 0x08ULL;
constexpr uint32_t  kEventDelayOut                     = 0x0B87DF4BU;

constexpr size_t    kInlineFiredBatchCapacity          = 32u;

struct DelayRec {
    uintptr_t entity;
    float     timeRemaining;
    uint32_t  pad;
    uintptr_t eventPtr;
};
static_assert(sizeof(DelayRec) == 0x18, "Unexpected DelayRec stride.");

using FnDelayUpdaterRemove = void(__fastcall*)(void* updater, void* entity, uint8_t removeMultiple);
using FnEntityBusFireEvent = void(__fastcall*)(void* bus, void* data, void* entityEvent);
using FnEventScalarDtor    = void*(__fastcall*)(void* entityEvent, uint32_t flags);

#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
struct alignas(64) DelayDispatchThreadSlot {
    std::atomic<DWORD>    tid{0u};
    ActiveDelayBatchNode* head = nullptr;
};
#pragma warning(pop)
static_assert(std::is_trivially_destructible_v<DelayDispatchThreadSlot>);

ru::ThreadSlotTable<DelayDispatchThreadSlot, 16u> g_dispatchTlsSlots{};
std::atomic<uint32_t>                             g_activeDispatchDepth{0u};

ru::NoDestruct<SafetyHookInline> g_removeDelayEventHook{};
std::atomic<bool>                g_hooksInstalled{false};
std::atomic<uint64_t>            g_tombstonedCount{0ULL};
std::atomic<uint64_t>            g_skippedStaleCount{0ULL};
std::atomic<uint64_t>            g_purgedExtraOnDestroyCount{0ULL};

ru::seh::FaultSite g_delayLivenessFault{"DelayEntityFix::Liveness"};
ru::seh::FaultSite g_delayUpdaterFault{"DelayEntityFix::Updater"};
ru::seh::FaultSite g_delayEventDtorFault{"DelayEntityFix::EventDtor"};

bool ShouldLogCount(uint64_t count) noexcept {
    return count <= 8ULL || (count % 64ULL) == 0ULL;
}

void TombstoneEntityInActiveBatches(uintptr_t entityAddr) noexcept {
    if (entityAddr == 0 || g_activeDispatchDepth.load(std::memory_order_acquire) == 0u) {
        return;
    }
    DelayDispatchThreadSlot* slot = g_dispatchTlsSlots.Find(GetCurrentThreadId());
    if (!slot) {
        return;
    }

    uint64_t hits = 0;
    for (ActiveDelayBatchNode* node = slot->head; node != nullptr; node = node->prev) {
        if (!node->items) {
            continue;
        }
        for (size_t i = node->nextIndex; i < node->count; ++i) {
            if (node->items[i].entity == entityAddr) {
                node->items[i].entity = 0;
                ++hits;
            }
        }
    }

    if (hits > 0) {
        const uint64_t total = g_tombstonedCount.fetch_add(hits, std::memory_order_relaxed) + hits;
        if (ShouldLogCount(total)) {
            log::Warn(
                "DelayEntityFix: tombstoned %llu pending Pass-2 dispatch(es) for destroyed entity 0x%llX (total=%llu).",
                static_cast<unsigned long long>(hits),
                static_cast<unsigned long long>(entityAddr),
                static_cast<unsigned long long>(total));
        }
    }
}

bool DestroyEntityEventSeh(uintptr_t eventAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(eventAddr)) {
        return false;
    }
    FnEventScalarDtor dtor = nullptr;
    __try {
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(eventAddr);
        if (!ru::seh::IsPlausibleUserPtr(vt)) {
            return false;
        }
        const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>(vt + 0x20ULL);
        if (!ru::seh::IsPlausibleUserPtr(fnAddr)) {
            return false;
        }
        dtor = reinterpret_cast<FnEventScalarDtor>(fnAddr);
    } __except (ru::seh::RecordFaultFilter(g_delayEventDtorFault, GetExceptionCode())) {
        return false;
    }

    dtor(reinterpret_cast<void*>(eventAddr), 1u);
    return true;
}

bool ReadRealmAndUpdaterSeh(
    uintptr_t entityAddr,
    uintptr_t globalUpdatersAddr,
    uintptr_t& outUpdaterAddr,
    uint8_t& outPendingCount) noexcept {
    outUpdaterAddr  = 0;
    outPendingCount = 0;
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }
    __try {
        outPendingCount = *reinterpret_cast<const uint8_t*>(entityAddr + kOffDelayPendingCount);
        const uint32_t realm = *reinterpret_cast<const uint32_t*>(entityAddr + kOffEntityFlags) & 1u;
        const uintptr_t updaterAddr =
            *reinterpret_cast<const uintptr_t*>(globalUpdatersAddr + static_cast<uintptr_t>(realm) * sizeof(uintptr_t));
        if (ru::seh::IsPlausibleUserPtr(updaterAddr)) {
            outUpdaterAddr = updaterAddr;
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_delayUpdaterFault, GetExceptionCode())) {
        outUpdaterAddr  = 0;
        outPendingCount = 0;
        return false;
    }
}

bool IsUpdaterNonEmptySeh(uintptr_t updaterAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return false;
    }
    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecEnd);
        return ru::seh::IsPlausibleUserPtr(begin) && end > begin && ((end - begin) % sizeof(DelayRec)) == 0ULL;
    } __except (ru::seh::RecordFaultFilter(g_delayUpdaterFault, GetExceptionCode())) {
        return false;
    }
}

// Pops up to `maxBatch` matching records for `entityAddr` from a RandomDelayEntity updater vector
// into `outEvents` (mirrors 0x140228160 without stopping after the first entry or trusting +0x30).
bool PopMatchingRandomDelayBatchSeh(
    uintptr_t updaterAddr,
    uintptr_t entityAddr,
    uintptr_t* outEvents,
    size_t maxBatch,
    size_t& outPopped,
    bool& outHasMore) noexcept {
    outPopped  = 0;
    outHasMore = false;
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr) || !ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return false;
    }

    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecEnd);
        if (!ru::seh::IsPlausibleUserPtr(begin) || end < begin || ((end - begin) % sizeof(DelayRec)) != 0ULL) {
            return false;
        }
        auto* cur    = reinterpret_cast<DelayRec*>(begin);
        auto* curEnd = reinterpret_cast<DelayRec*>(end);
        while (cur != curEnd) {
            if (cur->entity == entityAddr) {
                if (outPopped >= maxBatch) {
                    outHasMore = true;
                    return true;
                }
                outEvents[outPopped++] = cur->eventPtr;
                --curEnd;
                *cur = *curEnd;
                *reinterpret_cast<uintptr_t*>(updaterAddr + kOffUpdaterVecEnd) =
                    reinterpret_cast<uintptr_t>(curEnd);
            } else {
                ++cur;
            }
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_delayUpdaterFault, GetExceptionCode())) {
        return false;
    }
}

size_t RemoveAllFromRandomDelayUpdater(uintptr_t updaterAddr, uintptr_t entityAddr) noexcept {
    uintptr_t eventsBatch[8]{};
    size_t    totalRemoved = 0;
    for (;;) {
        size_t popped  = 0;
        bool   hasMore = false;
        if (!PopMatchingRandomDelayBatchSeh(
                updaterAddr, entityAddr, eventsBatch, std::size(eventsBatch), popped, hasMore)) {
            break;
        }
        for (size_t i = 0; i < popped; ++i) {
            if (eventsBatch[i] != 0) {
                DestroyEntityEventSeh(eventsBatch[i]);
            }
        }
        totalRemoved += popped;
        if (!hasMore || popped == 0u) {
            break;
        }
    }
    return totalRemoved;
}

// Replacement for fb::DelayEntity::removeDelayEvent (0x140227F10):
// Removes pending updater record(s) whenever m_addedToUpdaterCount != 0 without checking
// `0.0f < *getDelay()`, fixing AutoStart=1/Delay=0.0f and dynamically zeroed DelayEntities.
void __fastcall Hooked_DelayEntityRemoveDelayEvent(void* self, uint8_t removeMultiple) {
    const auto entityAddr = reinterpret_cast<uintptr_t>(self);
    uintptr_t updaterAddr = 0;
    uint8_t   pending     = 0;
    if (!ReadRealmAndUpdaterSeh(entityAddr, kGlobalDelayUpdaters, updaterAddr, pending)) {
        return;
    }
    if (pending == 0u || updaterAddr == 0) {
        return;
    }

    auto removeFn = reinterpret_cast<FnDelayUpdaterRemove>(kAddrDelayUpdaterRemove);
    removeFn(reinterpret_cast<void*>(updaterAddr), self, removeMultiple);
}

// Replacement for fb::DelayEntity::onDestroy (vtable 0x141412550 slot 7 @ 0x141412588):
// Tombstones active Pass-2 batches and unconditionally removes every record matching `self`
// regardless of Delay <= 0.0f, RemoveDuplicateEvents, or uint8_t counter wrap.
void __fastcall Hooked_DelayEntityOnDestroy(void* self) {
    const auto entityAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return;
    }

    TombstoneEntityInActiveBatches(entityAddr);

    uintptr_t updaterAddr = 0;
    uint8_t   pending     = 0;
    if (ReadRealmAndUpdaterSeh(entityAddr, kGlobalDelayUpdaters, updaterAddr, pending) &&
        updaterAddr != 0 &&
        IsUpdaterNonEmptySeh(updaterAddr)) {
        auto removeFn = reinterpret_cast<FnDelayUpdaterRemove>(kAddrDelayUpdaterRemove);
        uintptr_t endBefore = 0;
        uintptr_t endAfter  = 0;
        const bool hadBefore = ru::seh::SafeReadPtr(updaterAddr + kOffUpdaterVecEnd, endBefore);
        removeFn(reinterpret_cast<void*>(updaterAddr), self, 1u);
        const bool hadAfter  = ru::seh::SafeReadPtr(updaterAddr + kOffUpdaterVecEnd, endAfter);
        if (pending == 0u && hadBefore && hadAfter && endAfter < endBefore) {
            const uint64_t total = g_purgedExtraOnDestroyCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
            if (ShouldLogCount(total)) {
                log::Warn(
                    "DelayEntityFix: purged orphaned DelayEntity 0x%llX with zero pending count on destroy (total=%llu).",
                    static_cast<unsigned long long>(entityAddr),
                    static_cast<unsigned long long>(total));
            }
        }
    }

    (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(entityAddr + kOffDelayPendingCount, 0u);
}

// Replacement for fb::RandomDelayEntity::onDestroy (vtable 0x141412600 slot 7 @ 0x141412638):
// Tombstones active Pass-2 batches and unconditionally purges all matching updater records.
void __fastcall Hooked_RandomDelayEntityOnDestroy(void* self) {
    const auto entityAddr = reinterpret_cast<uintptr_t>(self);
    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        return;
    }

    TombstoneEntityInActiveBatches(entityAddr);

    uintptr_t updaterAddr = 0;
    uint8_t   addedFlag   = 0;
    if (ReadRealmAndUpdaterSeh(entityAddr, kGlobalRandomDelayUpdaters, updaterAddr, addedFlag) &&
        updaterAddr != 0 &&
        IsUpdaterNonEmptySeh(updaterAddr)) {
        const size_t removed = RemoveAllFromRandomDelayUpdater(updaterAddr, entityAddr);
        if (addedFlag == 0u && removed > 0u) {
            const uint64_t total = g_purgedExtraOnDestroyCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
            if (ShouldLogCount(total)) {
                log::Warn(
                    "DelayEntityFix: purged orphaned RandomDelayEntity 0x%llX with cleared active flag on destroy (total=%llu).",
                    static_cast<unsigned long long>(entityAddr),
                    static_cast<unsigned long long>(total));
            }
        }
    }

    (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(entityAddr + kOffDelayPendingCount, 0u);
}

template <bool IsRandomDelay>
bool CollectExpiredRecsSeh(
    uintptr_t updaterAddr,
    float dt,
    size_t& inOutCursorIndex,
    FiredDelayItem* inlineBuf,
    size_t inlineCap,
    size_t& outInlineCount,
    bool& outHitInlineCap) noexcept {
    outInlineCount  = 0;
    outHitInlineCap = false;
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr)) {
        return false;
    }

    __try {
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecBegin);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(updaterAddr + kOffUpdaterVecEnd);
        if (!ru::seh::IsPlausibleUserPtr(begin) || end < begin || ((end - begin) % sizeof(DelayRec)) != 0ULL) {
            return false;
        }
        size_t count = (end - begin) / sizeof(DelayRec);
        if (inOutCursorIndex >= count) {
            return true;
        }

        auto* base = reinterpret_cast<DelayRec*>(begin);
        while (inOutCursorIndex < count) {
            DelayRec& rec = base[inOutCursorIndex];
            const float remaining = rec.timeRemaining - dt;
            if (remaining > 0.0f) {
                rec.timeRemaining = remaining;
                ++inOutCursorIndex;
                continue;
            }

            if (outInlineCount >= inlineCap) {
                // Leave rec.timeRemaining untouched so the continuation chunk resumes here cleanly.
                outHitInlineCap = true;
                return true;
            }

            rec.timeRemaining = remaining;
            if (ru::seh::IsPlausibleUserPtr(rec.entity)) {
                auto* pendingByte = reinterpret_cast<uint8_t*>(rec.entity + kOffDelayPendingCount);
                if constexpr (IsRandomDelay) {
                    *pendingByte = 0u;
                } else {
                    if (*pendingByte > 0u) {
                        --(*pendingByte);
                    }
                }
            }

            inlineBuf[outInlineCount++] = FiredDelayItem{rec.entity, rec.eventPtr};

            --count;
            rec = base[count];
            *reinterpret_cast<uintptr_t*>(updaterAddr + kOffUpdaterVecEnd) =
                begin + count * sizeof(DelayRec);
        }
        return true;
    } __except (ru::seh::RecordFaultFilter(g_delayUpdaterFault, GetExceptionCode())) {
        return false;
    }
}

template <bool IsRandomDelay>
void CollectRemainingExpiredToVector(
    uintptr_t updaterAddr,
    float dt,
    size_t& inOutCursorIndex,
    std::vector<FiredDelayItem>& outVec) {
    // Reuses the SEH collector in bounded chunks so no C++ unwinding happens inside __try.
    FiredDelayItem chunk[kInlineFiredBatchCapacity]{};
    for (;;) {
        size_t chunkCount = 0;
        bool   hitCap     = false;
        if (!CollectExpiredRecsSeh<IsRandomDelay>(
                updaterAddr, dt, inOutCursorIndex, chunk, std::size(chunk), chunkCount, hitCap)) {
            break;
        }
        for (size_t i = 0; i < chunkCount; ++i) {
            outVec.push_back(chunk[i]);
        }
        if (!hitCap) {
            break;
        }
    }
}

template <bool IsRandomDelay>
void RunGuardedDelayUpdaterUpdate(void* updater, const void* updateInfo) {
    const auto updaterAddr = reinterpret_cast<uintptr_t>(updater);
    const auto infoAddr    = reinterpret_cast<uintptr_t>(updateInfo);
    float dt = 0.0f;
    if (!ru::seh::IsPlausibleUserPtr(updaterAddr) ||
        !ru::seh::IsPlausibleUserPtr(infoAddr) ||
        !ru::seh::SafeReadF32(infoAddr + kOffUpdateInfoDeltaTime, dt)) {
        return;
    }

    FiredDelayItem inlineFired[kInlineFiredBatchCapacity]{};
    size_t         cursorIndex = 0;
    size_t         inlineCount = 0;
    bool           hitCap      = false;
    if (!CollectExpiredRecsSeh<IsRandomDelay>(
            updaterAddr, dt, cursorIndex, inlineFired, std::size(inlineFired), inlineCount, hitCap)) {
        return;
    }

    std::vector<FiredDelayItem> overflowFired;
    FiredDelayItem*             batchItems = inlineFired;
    size_t                      batchCount = inlineCount;
    if (hitCap) {
        overflowFired.reserve(inlineCount + kInlineFiredBatchCapacity);
        for (size_t i = 0; i < inlineCount; ++i) {
            overflowFired.push_back(inlineFired[i]);
        }
        CollectRemainingExpiredToVector<IsRandomDelay>(updaterAddr, dt, cursorIndex, overflowFired);
        batchItems = overflowFired.data();
        batchCount = overflowFired.size();
    }

    if (batchCount == 0u) {
        return;
    }

    auto busFireEvent = reinterpret_cast<FnEntityBusFireEvent>(kAddrEntityBusFireEvent);
    ScopedDelayDispatchBatch activeBatch(batchItems, batchCount);

    for (size_t i = 0; i < batchCount; ++i) {
        activeBatch.Advance(i + 1u);

        const uintptr_t entityAddr = batchItems[i].entity;
        const uintptr_t eventAddr  = batchItems[i].eventPtr;

        if (entityAddr != 0 && eventAddr != 0) {
            uintptr_t   busAddr    = 0;
            uintptr_t   dataAddr   = 0;
            const char* skipReason = nullptr;
            if (IsDelayEntityLiveForDispatchSeh(entityAddr, IsRandomDelay, busAddr, dataAddr, skipReason)) {
                if (ru::seh::WriteFieldSafeNoProtect<uint32_t>(eventAddr + kOffEventId, kEventDelayOut)) {
                    busFireEvent(
                        reinterpret_cast<void*>(busAddr),
                        reinterpret_cast<void*>(dataAddr),
                        reinterpret_cast<void*>(eventAddr));
                }
            } else {
                const uint64_t total = g_skippedStaleCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
                if (ShouldLogCount(total)) {
                    log::Warn(
                        "DelayEntityFix: skipped stale %s dispatch on 0x%llX (reason=%s, total=%llu).",
                        IsRandomDelay ? "RandomDelayEntity" : "DelayEntity",
                        static_cast<unsigned long long>(entityAddr),
                        skipReason ? skipReason : "unknown",
                        static_cast<unsigned long long>(total));
                }
            }
        }

        if (eventAddr != 0) {
            DestroyEntityEventSeh(eventAddr);
        }
    }
}

void __fastcall Hooked_DelayUpdaterUpdate(void* updater, const void* updateInfo) {
    RunGuardedDelayUpdaterUpdate<false>(updater, updateInfo);
}

void __fastcall Hooked_RandomDelayUpdaterUpdate(void* updater, const void* updateInfo) {
    RunGuardedDelayUpdaterUpdate<true>(updater, updateInfo);
}

} // namespace

ScopedDelayDispatchBatch::ScopedDelayDispatchBatch(FiredDelayItem* items, size_t count) noexcept {
    m_node.items     = items;
    m_node.nextIndex = 0;
    m_node.count     = count;
    m_node.prev      = nullptr;

    if (!items || count == 0u) {
        return;
    }

    if (DelayDispatchThreadSlot* slot = g_dispatchTlsSlots.Acquire(GetCurrentThreadId())) {
        m_node.prev = slot->head;
        slot->head  = &m_node;
        m_slot      = slot;
        m_active    = true;
        g_activeDispatchDepth.fetch_add(1u, std::memory_order_release);
    }
}

ScopedDelayDispatchBatch::~ScopedDelayDispatchBatch() noexcept {
    if (!m_active || !m_slot) {
        return;
    }

    auto* slot = static_cast<DelayDispatchThreadSlot*>(m_slot);
    slot->head = m_node.prev;
    if (slot->head == nullptr) {
        g_dispatchTlsSlots.Release(slot);
    }
    g_activeDispatchDepth.fetch_sub(1u, std::memory_order_release);
}

bool IsDelayEntityLiveForDispatchSeh(
    uintptr_t entityAddr,
    bool isRandomDelay,
    uintptr_t& outBus,
    uintptr_t& outData,
    const char*& outSkipReason) noexcept {
    outBus        = 0;
    outData       = 0;
    outSkipReason = nullptr;

    if (!ru::seh::IsPlausibleUserPtr(entityAddr)) {
        outSkipReason = "invalidEntityPtr";
        return false;
    }

    const uintptr_t expectedVtable = isRandomDelay ? kVtableRandomDelayEntity : kVtableDelayEntity;
    __try {
        if (*reinterpret_cast<const uintptr_t*>(entityAddr) != expectedVtable) {
            outSkipReason = "vtableMismatch";
            return false;
        }
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(entityAddr + kOffEntityFlags);
        if ((flags & kEntityFlagPendingDestroy) != 0u) {
            outSkipReason = "entityPendingDestroy";
            return false;
        }

        const uintptr_t busAddr  = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityBus);
        const uintptr_t dataAddr = *reinterpret_cast<const uintptr_t*>(entityAddr + kOffEntityData);
        if (!ru::seh::IsPlausibleUserPtr(busAddr)) {
            outSkipReason = "nullEntityBus";
            return false;
        }
        if (!ru::seh::IsPlausibleUserPtr(dataAddr)) {
            outSkipReason = "nullEntityData";
            return false;
        }

        // Follow LiteEntityBus and ProxyEntityBus parent links (mirror of fb::EntityBus::fireEvent
        // @ 0x14023CEE0 and fb::EntityBus::forwardBridgeEvent @ 0x140240650) and verify any reached
        // FullEntityBus still holds a live PropertyBusCacheData pointer.
        uintptr_t curBus    = busAddr;
        uintptr_t prevBus   = 0;
        uintptr_t curSource = dataAddr;
        for (int hop = 0; hop < 16; ++hop) {
            const uint32_t modeFlags = *reinterpret_cast<const uint32_t*>(curBus + kOffBusModeFlags);
            const uint32_t kind      = (modeFlags >> 26u) & 3u;
            if (kind == 1u) {
                const uintptr_t cacheData = *reinterpret_cast<const uintptr_t*>(curBus + kOffFullBusCacheDataFromBus);
                if (!ru::seh::IsPlausibleUserPtr(cacheData)) {
                    outSkipReason = "destroyedFullEntityBus";
                    return false;
                }
                outBus  = busAddr;
                outData = dataAddr;
                return true;
            }
            if (kind == 2u) {
                const uintptr_t parentBus = *reinterpret_cast<const uintptr_t*>(curBus + kOffBusParent);
                if (prevBus == parentBus || prevBus == curBus) {
                    outBus  = busAddr;
                    outData = dataAddr;
                    return true;
                }
                if (!ru::seh::IsPlausibleUserPtr(parentBus)) {
                    outSkipReason = "nullProxyParentBus";
                    return false;
                }
                prevBus = curBus;
                curBus  = parentBus;
                continue;
            }

            const uintptr_t expectedSource = *reinterpret_cast<const uintptr_t*>(curBus + kOffBusExpectedSource);
            if (curSource != 0 && curSource != expectedSource) {
                // EntityBus::fireEvent returns early without forwarding.
                outBus  = busAddr;
                outData = dataAddr;
                return true;
            }

            const uintptr_t parentBus = *reinterpret_cast<const uintptr_t*>(curBus + kOffBusParent);
            if (!ru::seh::IsPlausibleUserPtr(parentBus)) {
                outSkipReason = "nullParentEntityBus";
                return false;
            }
            const uintptr_t rawParentSource = *reinterpret_cast<const uintptr_t*>(curBus + kOffBusParentSource);
            prevBus   = curBus;
            curSource = ((rawParentSource & 1ULL) == 0ULL) ? rawParentSource : 0ULL;
            curBus    = parentBus;
        }

        outSkipReason = "entityBusChainTooDeep";
        return false;
    } __except (ru::seh::RecordFaultFilter(g_delayLivenessFault, GetExceptionCode())) {
        outBus        = 0;
        outData       = 0;
        outSkipReason = "sehFault";
        return false;
    }
}

void InstallDelayEntityFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        log::Warn("DelayEntityFix: host executable is not NFS14.exe v1.4.0.0 x64; skipping hooks.");
        return;
    }
    if (g_hooksInstalled.load(std::memory_order_acquire)) {
        return;
    }

    static constexpr uint8_t kSigRemoveDelayEvent[17] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, // mov [rsp+8], rbx
        0x57,                         // push rdi
        0x48, 0x83, 0xEC, 0x50,       // sub rsp, 0x50
        0x80, 0x79, 0x30, 0x00,       // cmp byte ptr [rcx+0x30], 0
        0x0F, 0xB6, 0xFA,             // movzx edi, dl
    };
    static constexpr uint8_t kSigDelayUpdaterRemove[16] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, // mov [rsp+8], rbx
        0x48, 0x89, 0x6C, 0x24, 0x10, // mov [rsp+0x10], rbp
        0x48, 0x89, 0x74, 0x24, 0x18, // mov [rsp+0x18], rsi
        0x57,                         // push rdi
    };
    static constexpr uint8_t kSigEntityBusFireEvent[15] = {
        0x40, 0x57,                   // push rdi
        0x48, 0x83, 0xEC, 0x20,       // sub rsp, 0x20
        0x8B, 0x41, 0x14,             // mov eax, [rcx+0x14]
        0x49, 0x8B, 0xF8,             // mov rdi, r8
        0x4C, 0x8B, 0xC9,             // mov r9, rcx
    };

    if (!ru::hooks::VerifyFunctionPdata(kAddrDelayEntityOnDestroy, kAddrDelayEntityOnDestroyEnd, "DelayEntity::onDestroy", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrRandomDelayEntityOnDestroy, kAddrRandomDelayEntityOnDestroyEnd, "RandomDelayEntity::onDestroy", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrDelayUpdaterUpdate, kAddrDelayUpdaterUpdateEnd, "DelayEntityUpdater::update", true) ||
        !ru::hooks::VerifyFunctionPdata(kAddrRandomDelayUpdaterUpdate, kAddrRandomDelayUpdaterUpdateEnd, "RandomDelayEntityUpdater::update", true) ||
        !ru::hooks::VerifyFunctionPdataAndPrologue(kAddrDelayUpdaterRemove, kAddrDelayUpdaterRemoveEnd, kSigDelayUpdaterRemove, sizeof(kSigDelayUpdaterRemove), "DelayEntityUpdater::remove", true) ||
        !ru::hooks::VerifyFunctionPdataAndPrologue(kAddrEntityBusFireEvent, kAddrEntityBusFireEventEnd, kSigEntityBusFireEvent, sizeof(kSigEntityBusFireEvent), "EntityBus::fireEvent", true)) {
        log::Warn("DelayEntityFix: .pdata or prologue mismatch; skipping hooks.");
        return;
    }

    if (!mem::IsMemoryReadable(kVtableDelayEntity, 0x48) ||
        !mem::IsMemoryReadable(kVtableRandomDelayEntity, 0x48) ||
        !mem::IsMemoryReadable(kVtableDelayUpdater, 0x28) ||
        !mem::IsMemoryReadable(kVtableRandomDelayUpdater, 0x28)) {
        log::Warn("DelayEntityFix: target vtables not readable; skipping hooks.");
        return;
    }

    if (*reinterpret_cast<const uintptr_t*>(kVtableDelayEntity) != kExpectedDelayEntityGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableRandomDelayEntity) != kExpectedRandomDelayEntityGetType ||
        *reinterpret_cast<const uintptr_t*>(kVtableDelayUpdater) != kExpectedDelayUpdaterDtor ||
        *reinterpret_cast<const uintptr_t*>(kVtableRandomDelayUpdater) != kExpectedDelayUpdaterDtor) {
        log::Warn("DelayEntityFix: vtable header signature mismatch; skipping hooks.");
        return;
    }

    void* origDelayDestroy   = nullptr;
    void* origRandomDestroy  = nullptr;
    void* origDelayUpdate    = nullptr;
    void* origRandomUpdate   = nullptr;

    const ru::hooks::VtablePatchSpec vtSpecs[] = {
        {kVtableSlotDelayEntityOnDestroy,       kAddrDelayEntityOnDestroy,       reinterpret_cast<void*>(&Hooked_DelayEntityOnDestroy),       &origDelayDestroy,  "DelayEntityFix::vtDelayOnDestroy"},
        {kVtableSlotRandomDelayEntityOnDestroy, kAddrRandomDelayEntityOnDestroy, reinterpret_cast<void*>(&Hooked_RandomDelayEntityOnDestroy), &origRandomDestroy, "DelayEntityFix::vtRandomDelayOnDestroy"},
        {kVtableSlotDelayUpdaterUpdate,         kAddrDelayUpdaterUpdate,         reinterpret_cast<void*>(&Hooked_DelayUpdaterUpdate),         &origDelayUpdate,   "DelayEntityFix::vtDelayUpdaterUpdate"},
        {kVtableSlotRandomDelayUpdaterUpdate,   kAddrRandomDelayUpdaterUpdate,   reinterpret_cast<void*>(&Hooked_RandomDelayUpdaterUpdate),   &origRandomUpdate,  "DelayEntityFix::vtRandomDelayUpdaterUpdate"},
    };

    ru::hooks::HookTransaction tx;
    if (!tx.AddInlineVerified(
            g_removeDelayEventHook,
            kAddrDelayRemoveEvent,
            kAddrDelayRemoveEventEnd,
            kSigRemoveDelayEvent,
            sizeof(kSigRemoveDelayEvent),
            reinterpret_cast<void*>(&Hooked_DelayEntityRemoveDelayEvent),
            "DelayEntityFix::removeDelayEvent",
            true) ||
        !tx.AddVtablePatchTable(vtSpecs, std::size(vtSpecs))) {
        tx.Rollback();
        return;
    }

    tx.Commit();
    g_hooksInstalled.store(true, std::memory_order_release);

    log::Debug(
        "DelayEntityFix: armed DelayEntity/RandomDelayEntity lifecycle & Pass-2 guards (remove=0x%llX, vtDestroy=0x%llX/0x%llX, vtUpdate=0x%llX/0x%llX).",
        static_cast<unsigned long long>(kAddrDelayRemoveEvent),
        static_cast<unsigned long long>(kVtableSlotDelayEntityOnDestroy),
        static_cast<unsigned long long>(kVtableSlotRandomDelayEntityOnDestroy),
        static_cast<unsigned long long>(kVtableSlotDelayUpdaterUpdate),
        static_cast<unsigned long long>(kVtableSlotRandomDelayUpdaterUpdate));
}

} // namespace ru::frostbite
