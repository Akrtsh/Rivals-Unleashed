// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace ru::time {

inline std::atomic<int64_t> g_qpcFreq{0};

inline int64_t QpcFreq() noexcept {
    int64_t f = g_qpcFreq.load(std::memory_order_acquire);
    if (f == 0) {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        f = (li.QuadPart > 0) ? li.QuadPart : 1;
        g_qpcFreq.store(f, std::memory_order_release);
    }
    return f;
}

inline int64_t NowQpc() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline double QpcToMs(int64_t ticks) noexcept {
    return (static_cast<double>(ticks) * 1000.0) / static_cast<double>(QpcFreq());
}

inline double NowMs() noexcept {
    return QpcToMs(NowQpc());
}

} // namespace ru::time
