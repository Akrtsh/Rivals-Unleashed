// SPDX-License-Identifier: MIT
#pragma once

#include "core/Locks.h"
#include "core/Logger.h"

#include <atomic>
#include <cstddef>

namespace ru {

// Append-only, fixed-capacity, trivially destructible callback list.
// Safe to register during single-threaded bootstrap and dispatch concurrently.
template <typename Fn, size_t Capacity>
struct CallbackList {
    const char*         name = "unnamed";
    SRWLOCK             registerLock = SRWLOCK_INIT;
    std::atomic<Fn>     slots[Capacity]{};
    std::atomic<size_t> count{0u};

    bool Register(Fn fn) noexcept {
        if (fn == nullptr) {
            return false;
        }
        ru::SrwExclusiveLock lock(registerLock);
        const size_t current = count.load(std::memory_order_relaxed);
        for (size_t i = 0u; i < current; ++i) {
            if (slots[i].load(std::memory_order_relaxed) == fn) {
                return false;
            }
        }
        if (current < Capacity) {
            slots[current].store(fn, std::memory_order_release);
            count.store(current + 1u, std::memory_order_release);
            return true;
        }
        ru::log::Error(
            "Callbacks: %s registry capacity (%zu) exceeded; callback dropped.",
            name,
            Capacity);
        return false;
    }

    size_t Count() const noexcept {
        const size_t n = count.load(std::memory_order_acquire);
        return (n > Capacity) ? Capacity : n;
    }

    template <typename InvokeFn>
    void ForEach(InvokeFn&& invoke) const noexcept {
        const size_t n = Count();
        for (size_t i = 0u; i < n; ++i) {
            Fn fn = slots[i].load(std::memory_order_acquire);
            if (fn != nullptr) {
                invoke(fn);
            }
        }
    }

    template <typename InvokeFn>
    void ForEachReverse(InvokeFn&& invoke) const noexcept {
        const size_t n = Count();
        for (size_t i = n; i > 0u; --i) {
            Fn fn = slots[i - 1u].load(std::memory_order_acquire);
            if (fn != nullptr) {
                invoke(fn);
            }
        }
    }
};

} // namespace ru
