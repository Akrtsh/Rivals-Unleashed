// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace ru::frostbite {

// Shared expired DelayEntity / RandomDelayEntity dispatch entry used by Pass 2
// of DelayEntityUpdater::update and SinglePlayerPauseFix::PumpDelayEntities.
struct FiredDelayItem {
    uintptr_t entity   = 0;
    uintptr_t eventPtr = 0;
};

// Active Pass-2 dispatch batch node linked onto the current thread's slot in
// DelayEntityFix's zero-.tls ThreadSlotTable so re-entrant DelayEntity::onDestroy
// and RandomDelayEntity::onDestroy calls tombstone remaining entries in place.
struct ActiveDelayBatchNode {
    FiredDelayItem*       items     = nullptr;
    size_t                nextIndex = 0;
    size_t                count     = 0;
    ActiveDelayBatchNode* prev      = nullptr;
};

// RAII guard registering an active Pass-2 delay dispatch batch on the current thread.
class ScopedDelayDispatchBatch {
public:
    ScopedDelayDispatchBatch(FiredDelayItem* items, size_t count) noexcept;
    ~ScopedDelayDispatchBatch() noexcept;

    ScopedDelayDispatchBatch(const ScopedDelayDispatchBatch&) = delete;
    ScopedDelayDispatchBatch& operator=(const ScopedDelayDispatchBatch&) = delete;

    void Advance(size_t nextIndex) noexcept { m_node.nextIndex = nextIndex; }

private:
    ActiveDelayBatchNode m_node{};
    void*                m_slot   = nullptr;
    bool                 m_active = false;
};

// Verifies under SEH that a DelayEntity (or RandomDelayEntity when `isRandomDelay` is true)
// is still live, not pending destruction, and attached to a live EntityBus with non-null
// FullEntityBus PropertyBusCacheData before dispatching EntityBus::fireEvent.
bool IsDelayEntityLiveForDispatchSeh(
    uintptr_t entityAddr,
    bool isRandomDelay,
    uintptr_t& outBus,
    uintptr_t& outData,
    const char*& outSkipReason) noexcept;

// Fixes vanilla Frostbite DelayEntity / RandomDelayEntity updater use-after-free bugs:
// - Removes the bogus `Delay > 0.0f` gate in DelayEntity::removeDelayEvent (0x140227F10)
//   so AutoStart=1/Delay=0.0f and dynamically zeroed DelayEntities are removed on destroy/reset.
// - Unconditionally purges all matching updater records in DelayEntity::onDestroy (0x140222010)
//   and RandomDelayEntity::onDestroy (0x140222040), regardless of RemoveDuplicateEvents or
//   uint8_t pending-count wrap.
// - Tombstones and validates Pass-2 dispatch batches in DelayEntityUpdater<DelayEntity>::update
//   (0x140225A20) and RandomDelayEntityUpdater::update (0x140225BF0) against re-entrant teardown.
void InstallDelayEntityFix();

} // namespace ru::frostbite
