// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru {

// Fixed-capacity set-associative LRU cache protected by an SRWLOCK with a lock-free
// active-set bitmask. EntryT must expose `uintptr_t key` (0 = empty) and `uint64_t lastSeq`.
template <typename EntryT, size_t Sets, size_t Ways>
struct SetAssociativeLruCache {
    static_assert((Sets & (Sets - 1u)) == 0u && Sets <= 64u, "Sets must be a power of two <= 64");

    SRWLOCK               lock = SRWLOCK_INIT;
    EntryT                entries[Sets * Ways]{};
    uint64_t              seq = 0;
    std::atomic<uint64_t> activeSetMask{0ULL};

    static size_t HashKey(uintptr_t key) noexcept {
        return static_cast<size_t>(((key >> 4u) ^ (key >> 11u)) & (Sets - 1u));
    }

    bool IsSetActive(size_t setIdx) const noexcept {
        return (activeSetMask.load(std::memory_order_acquire) & (1ULL << setIdx)) != 0ULL;
    }

    void SetActive(size_t setIdx) noexcept {
        activeSetMask.fetch_or(1ULL << setIdx, std::memory_order_release);
    }

    template <typename IsActiveFn>
    void RecomputeActive(size_t setIdx, IsActiveFn&& isActive) noexcept {
        const size_t base = setIdx * Ways;
        for (size_t w = 0u; w < Ways; ++w) {
            if (isActive(entries[base + w])) {
                return;
            }
        }
        activeSetMask.fetch_and(~(1ULL << setIdx), std::memory_order_release);
    }

    // Caller holds `lock`. Returns matching entry or nullptr, plus LRU replacement candidate.
    EntryT* Probe(size_t setIdx, uintptr_t key, EntryT*& outVictim) noexcept {
        const size_t base = setIdx * Ways;
        EntryT* empty  = nullptr;
        EntryT* oldest = &entries[base];
        for (size_t w = 0u; w < Ways; ++w) {
            EntryT& e = entries[base + w];
            if (e.key == key) {
                outVictim = &e;
                return &e;
            }
            if (e.key == 0ULL && empty == nullptr) {
                empty = &e;
            }
            if (e.lastSeq < oldest->lastSeq) {
                oldest = &e;
            }
        }
        outVictim = (empty != nullptr) ? empty : oldest;
        return nullptr;
    }
};

// Small direct-scanned LRU slot table protected by an SRWLOCK.
// EntryT must expose `uintptr_t key` (0 = empty) and `uint64_t lastSeq` (or `uint32_t`).
template <typename EntryT, size_t Capacity>
struct FixedLruTable {
    SRWLOCK  lock = SRWLOCK_INIT;
    EntryT   entries[Capacity]{};
    uint64_t seq = 0;

    // Caller holds `lock`. Returns matching entry or nullptr, plus empty/LRU replacement candidate.
    EntryT* Probe(uintptr_t key, EntryT*& outVictim) noexcept {
        EntryT* empty  = nullptr;
        EntryT* oldest = &entries[0];
        for (size_t i = 0u; i < Capacity; ++i) {
            EntryT& e = entries[i];
            if (e.key == key) {
                outVictim = &e;
                return &e;
            }
            if (e.key == 0ULL && empty == nullptr) {
                empty = &e;
            }
            if (e.lastSeq < oldest->lastSeq) {
                oldest = &e;
            }
        }
        outVictim = (empty != nullptr) ? empty : oldest;
        return nullptr;
    }

    EntryT* FindOrAllocate(uintptr_t key, bool& outCreated) noexcept {
        EntryT* victim = nullptr;
        if (EntryT* hit = Probe(key, victim)) {
            hit->lastSeq = ++seq;
            outCreated = false;
            return hit;
        }
        *victim = EntryT{};
        victim->key = key;
        victim->lastSeq = ++seq;
        outCreated = true;
        return victim;
    }
};

} // namespace ru
