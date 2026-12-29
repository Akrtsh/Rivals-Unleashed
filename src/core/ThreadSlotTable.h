// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru {

// Zero-.tls$ lock-free per-thread open-addressed slot table.
// SlotT must expose `std::atomic<DWORD> tid{0u};` (0 = free).
template <typename SlotT, size_t Capacity>
class ThreadSlotTable {
    static_assert(Capacity >= 2u && (Capacity & (Capacity - 1u)) == 0u,
                  "ThreadSlotTable capacity must be a power of two");

public:
    static constexpr size_t kCapacity = Capacity;
    static constexpr size_t kMask     = Capacity - 1u;

    SlotT* Find(DWORD tid) noexcept {
        if (tid == 0u || m_activeCount.load(std::memory_order_acquire) == 0u) {
            return nullptr;
        }
        const size_t start = static_cast<size_t>(tid) & kMask;
        for (size_t i = 0u; i < Capacity; ++i) {
            SlotT& s = m_slots[(start + i) & kMask];
            if (s.tid.load(std::memory_order_acquire) == tid) {
                return &s;
            }
        }
        return nullptr;
    }

    bool HasActiveSlots() const noexcept {
        return m_activeCount.load(std::memory_order_acquire) != 0u;
    }

    uint32_t ActiveCount() const noexcept {
        return m_activeCount.load(std::memory_order_acquire);
    }

    SlotT* Acquire(DWORD tid) noexcept {
        if (tid == 0u) {
            return nullptr;
        }
        const size_t start = static_cast<size_t>(tid) & kMask;
        if (m_activeCount.load(std::memory_order_acquire) != 0u) {
            for (size_t i = 0u; i < Capacity; ++i) {
                SlotT& s = m_slots[(start + i) & kMask];
                if (s.tid.load(std::memory_order_acquire) == tid) {
                    return &s;
                }
            }
        }
        for (size_t i = 0u; i < Capacity; ++i) {
            SlotT& s = m_slots[(start + i) & kMask];
            DWORD expected = 0u;
            // Increment m_activeCount before claiming s.tid so concurrent Find() never skips
            // scanning while a newly claimed slot is visible.
            m_activeCount.fetch_add(1u, std::memory_order_acq_rel);
            if (s.tid.compare_exchange_strong(
                    expected, tid, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return &s;
            }
            m_activeCount.fetch_sub(1u, std::memory_order_release);
            if (expected == tid) {
                return &s;
            }
        }
        return nullptr;
    }

    template <typename IsStaleFn>
    SlotT* AcquireOrRecycle(DWORD tid, IsStaleFn&& isStale) noexcept {
        if (SlotT* existing = Acquire(tid)) {
            return existing;
        }
        if (tid == 0u) {
            return nullptr;
        }
        const size_t start = static_cast<size_t>(tid) & kMask;
        for (size_t i = 0u; i < Capacity; ++i) {
            SlotT& s = m_slots[(start + i) & kMask];
            DWORD owner = s.tid.load(std::memory_order_acquire);
            if (owner != 0u && isStale(s)) {
                if (s.tid.compare_exchange_strong(
                        owner, tid, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return &s;
                }
            }
        }
        return nullptr;
    }

    SlotT* FindCurrent() noexcept {
        return Find(GetCurrentThreadId());
    }

    SlotT* AcquireCurrent() noexcept {
        return Acquire(GetCurrentThreadId());
    }

    SlotT* AcquireOrVictim(DWORD tid) noexcept {
        if (SlotT* slot = Acquire(tid)) {
            return slot;
        }
        if (tid == 0u) {
            return nullptr;
        }
        const size_t victimIdx =
            static_cast<size_t>(m_victimCursor.fetch_add(1u, std::memory_order_relaxed)) & kMask;
        SlotT& victim = m_slots[victimIdx];
        m_activeCount.fetch_add(1u, std::memory_order_acq_rel);
        if (victim.tid.exchange(tid, std::memory_order_acq_rel) != 0u) {
            m_activeCount.fetch_sub(1u, std::memory_order_acq_rel);
        }
        return &victim;
    }

    SlotT* AcquireCurrentOrVictim() noexcept {
        return AcquireOrVictim(GetCurrentThreadId());
    }

    void Release(SlotT* slot, DWORD expectedTid) noexcept {
        if (slot != nullptr && expectedTid != 0u) {
            DWORD cur = expectedTid;
            if (slot->tid.compare_exchange_strong(
                    cur, 0u, std::memory_order_acq_rel, std::memory_order_acquire)) {
                m_activeCount.fetch_sub(1u, std::memory_order_release);
            }
        }
    }

    void Release(SlotT* slot) noexcept {
        Release(slot, GetCurrentThreadId());
    }

    SlotT* Data() noexcept { return m_slots; }
    const SlotT* Data() const noexcept { return m_slots; }
    SlotT& operator[](size_t i) noexcept { return m_slots[i]; }
    const SlotT& operator[](size_t i) const noexcept { return m_slots[i]; }

private:
    SlotT m_slots[Capacity]{};
    std::atomic<uint32_t> m_activeCount{0u};
    std::atomic<uint32_t> m_victimCursor{0u};
};

} // namespace ru
