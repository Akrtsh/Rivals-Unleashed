// SPDX-License-Identifier: MIT
#pragma once

#include "core/NoDestruct.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace ru::hooks {

// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
inline constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);

// Verifies RtlLookupFunctionEntry(.pdata) bounds for `fnStart`.
// When `exactEnd` is false, checks actualEnd >= expectedEnd; when true, checks actualEnd == expectedEnd.
bool VerifyFunctionPdata(
    uintptr_t fnStart,
    uintptr_t expectedEnd,
    const char* label,
    bool exactEnd = false) noexcept;

// Verifies RtlLookupFunctionEntry(.pdata) bounds for the function containing `siteAddr`.
bool VerifyFunctionPdataContaining(
    uintptr_t siteAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    const char* label,
    bool exactEnd = true) noexcept;

// Verifies `len` readable bytes at `addr` match `expected`.
bool VerifyPrologueBytes(
    uintptr_t addr,
    const uint8_t* expected,
    size_t len,
    const char* label) noexcept;

// Verifies `len` readable bytes at `addr` match `expected`, or accepts an already-installed
// x64 SafetyHook JMP stub (E9 rel32 or FF 25 [rip+disp32]) when another subsystem hooks first.
bool VerifyPrologueOrChainedJmp(
    uintptr_t addr,
    const uint8_t* expected,
    size_t len,
    const char* label) noexcept;

// Verifies both .pdata bounds and unpacked prologue bytes before hooking.
bool VerifyFunctionPdataAndPrologue(
    uintptr_t fnStart,
    uintptr_t expectedEnd,
    const uint8_t* expectedPrologue,
    size_t prologueLen,
    const char* label,
    bool exactEnd = false) noexcept;

// Standalone inline/mid hook installation helpers (StartDisabled -> enable -> reset on failure)
// for single-site or lazy hooks outside a multi-site HookTransaction.
bool InstallInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept;

bool InstallInlineHookVerified(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    uintptr_t expectedEnd,
    const uint8_t* prologue,
    size_t prologueLen,
    void* detour,
    const char* label,
    bool exactEnd = false) noexcept;

bool InstallMidHook(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    safetyhook::MidHookFn detour,
    const char* label,
    bool hotWorker = false) noexcept;

struct VerifyTargetSpec {
    uintptr_t      addr = 0;
    uintptr_t      funcBegin = 0; // 0 = use addr as funcBegin when funcEnd != 0
    uintptr_t      funcEnd = 0;   // 0 = skip .pdata check (leaf function or byte-only site)
    const uint8_t* sig = nullptr;
    size_t         sigLen = 0;
    const char*    label = nullptr;
    bool           exactEnd = true;
    bool           allowChainedJmp = false;
};

bool VerifyTargetTable(const VerifyTargetSpec* specs, size_t count) noexcept;

struct BytePatchSpec {
    uintptr_t   addr = 0;
    const void* expected = nullptr;
    const void* replacement = nullptr;
    size_t      size = 0;
    const char* label = nullptr;
};

struct InlineHookSpec {
    ru::NoDestruct<SafetyHookInline>* slot = nullptr;
    uintptr_t                         target = 0;
    uintptr_t                         expectedEnd = 0;
    const uint8_t*                    sig = nullptr;
    size_t                            sigLen = 0;
    void*                             detour = nullptr;
    const char*                       label = nullptr;
    bool                              exactEnd = true;
};

struct MidHookSpec {
    ru::NoDestruct<SafetyHookMid>* slot = nullptr;
    uintptr_t                      target = 0;
    uintptr_t                      funcBegin = 0;
    uintptr_t                      funcEnd = 0;
    const uint8_t*                 sig = nullptr;
    size_t                         sigLen = 0;
    safetyhook::MidHookFn          detour = nullptr;
    const char*                    label = nullptr;
    bool                           exactEnd = true;
    bool                           hotWorker = false;
};

struct VtablePatchSpec {
    uintptr_t            slotAddr = 0;
    uintptr_t            expectedFunc = 0;
    void*                newFunc = nullptr;
    void**               outOrig = nullptr;
    const char*          label = nullptr;
    std::atomic<void*>*  outOrigAtomic = nullptr;
};

size_t InstallInlineHookTable(const InlineHookSpec* specs, size_t count) noexcept;
size_t InstallMidHookTable(const MidHookSpec* specs, size_t count) noexcept;

// Stack-only RAII active-call counter guard paired with DrainActiveCalls().
template <typename CounterT>
class ScopedActiveCall {
public:
    explicit ScopedActiveCall(std::atomic<CounterT>& counter) noexcept : m_counter(counter) {
        m_counter.fetch_add(static_cast<CounterT>(1), std::memory_order_acq_rel);
    }
    ~ScopedActiveCall() noexcept {
        m_counter.fetch_sub(static_cast<CounterT>(1), std::memory_order_acq_rel);
    }
    ScopedActiveCall(const ScopedActiveCall&) = delete;
    ScopedActiveCall& operator=(const ScopedActiveCall&) = delete;

private:
    std::atomic<CounterT>& m_counter;
};

// Zero-TLS, cache-line-striped active-call counter for hooks called concurrently from
// parallel JobManager worker threads (eliminates cross-core MESI cache-line bouncing).
class StripedCallCounter {
public:
    static constexpr size_t kStripeCount = 16u;

#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
    struct alignas(64) Stripe {
        std::atomic<uint32_t> count{0u};
    };
#pragma warning(pop)

    std::atomic<uint32_t>& StripeForStackAddr(const void* stackAddr) noexcept {
        // Distinct thread stacks are separated by >= 64 KB (typically 1 MB); hashing the
        // stack address spreads concurrent worker threads across separate 64-byte cache lines
        // with zero TLS and zero syscalls.
        const uintptr_t v = reinterpret_cast<uintptr_t>(stackAddr) >> 16u;
        const size_t idx = static_cast<size_t>((v * 0x9E3779B97F4A7C15ULL) >> 60u);
        return m_stripes[idx].count;
    }

    bool IsZero() const noexcept {
        for (size_t i = 0u; i < kStripeCount; ++i) {
            if (m_stripes[i].count.load(std::memory_order_acquire) != 0u) {
                return false;
            }
        }
        return true;
    }

private:
    Stripe m_stripes[kStripeCount]{};
};

// Stack-only RAII active-call guard for StripedCallCounter.
class ScopedStripedActiveCall {
public:
    explicit ScopedStripedActiveCall(StripedCallCounter& counter) noexcept
        : m_stripe(counter.StripeForStackAddr(this)) {
        m_stripe.fetch_add(1u, std::memory_order_acq_rel);
    }
    ~ScopedStripedActiveCall() noexcept {
        m_stripe.fetch_sub(1u, std::memory_order_acq_rel);
    }
    ScopedStripedActiveCall(const ScopedStripedActiveCall&) = delete;
    ScopedStripedActiveCall& operator=(const ScopedStripedActiveCall&) = delete;

private:
    std::atomic<uint32_t>& m_stripe;
};

// Spins in 1 ms sleeps until `counter == 0` or `maxWaitMs` expires. Returns true if drained to zero.
bool DrainActiveCalls(std::atomic<uint32_t>& counter, int maxWaitMs = 200) noexcept;
bool DrainActiveCalls(std::atomic<int>& counter, int maxWaitMs = 200) noexcept;
bool DrainActiveCalls(StripedCallCounter& counter, int maxWaitMs = 200) noexcept;

// Stack-only RAII transaction for atomic multi-site hook/vtable/byte-patch installation.
// Rolls back all applied mutations in reverse order if Commit() is not called before destruction.
class HookTransaction {
public:
    static constexpr size_t kMaxEntries       = 32u;
    static constexpr size_t kMaxDrainCounters = 4u;

    HookTransaction() noexcept = default;
    ~HookTransaction() noexcept {
        if (!m_committed) {
            Rollback();
        }
    }

    HookTransaction(const HookTransaction&) = delete;
    HookTransaction& operator=(const HookTransaction&) = delete;

    // Optional active-call counters drained on Rollback() after disabling live hooks.
    // SetDrainCounter replaces any previously bound counters; AddDrainCounter appends up to kMaxDrainCounters.
    void SetDrainCounter(std::atomic<uint32_t>* counter, int maxWaitMs = 200) noexcept;
    void SetDrainCounter(std::atomic<int>* counter, int maxWaitMs = 200) noexcept;
    void SetDrainCounter(StripedCallCounter* counter, int maxWaitMs = 200) noexcept;
    void AddDrainCounter(std::atomic<uint32_t>* counter, int maxWaitMs = 200) noexcept;
    void AddDrainCounter(std::atomic<int>* counter, int maxWaitMs = 200) noexcept;
    void AddDrainCounter(StripedCallCounter* counter, int maxWaitMs = 200) noexcept;

    bool AddInline(
        ru::NoDestruct<SafetyHookInline>& slot,
        uintptr_t target,
        void* detour,
        const char* label) noexcept;

    bool AddInlineVerified(
        ru::NoDestruct<SafetyHookInline>& slot,
        uintptr_t target,
        uintptr_t expectedEnd,
        const uint8_t* prologue,
        size_t prologueLen,
        void* detour,
        const char* label,
        bool exactEnd = false) noexcept;

    bool AddMid(
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t target,
        safetyhook::MidHookFn detour,
        const char* label,
        bool hotWorker = false) noexcept;

    bool AddMidVerified(
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t target,
        const uint8_t* expectedBytes,
        size_t expectedLen,
        safetyhook::MidHookFn detour,
        const char* label,
        bool hotWorker = false) noexcept;

    bool AddMidInFunctionVerified(
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t target,
        uintptr_t funcBegin,
        uintptr_t funcEnd,
        const uint8_t* expectedBytes,
        size_t expectedLen,
        safetyhook::MidHookFn detour,
        const char* label,
        bool exactEnd = true,
        bool hotWorker = false) noexcept;

    bool AddInlineTable(const InlineHookSpec* specs, size_t count) noexcept;
    bool AddMidTable(const MidHookSpec* specs, size_t count) noexcept;
    bool AddVtablePatchTable(const VtablePatchSpec* specs, size_t count) noexcept;
    bool AddBytePatchTable(const BytePatchSpec* specs, size_t count) noexcept;

    bool AddVtablePatch(
        uintptr_t slotAddr,
        void* newFunc,
        void** outOrig,
        const char* label) noexcept;

    bool AddVtablePatchVerified(
        uintptr_t slotAddr,
        uintptr_t expectedFunc,
        void* newFunc,
        void** outOrig,
        const char* label,
        std::atomic<void*>* outOrigAtomic = nullptr) noexcept;

    bool AddBytePatchVerified(
        uintptr_t addr,
        const void* expected,
        const void* replacement,
        size_t size,
        const char* label) noexcept;

    void Commit() noexcept;
    void Rollback() noexcept;

private:
    enum class Kind : uint8_t {
        Inline = 0,
        Mid    = 1,
        Vtable = 2,
        Bytes  = 3,
    };

    struct Entry {
        Kind        kind = Kind::Inline;
        void*       slotPtr = nullptr;
        uintptr_t   target = 0;
        void*               origPtr = nullptr;
        void**              outOrigPtr = nullptr;
        std::atomic<void*>* outOrigAtomic = nullptr;
        const char*         label = nullptr;
        uint8_t     origBytes[32]{};
        size_t      byteLen = 0;
        bool        revertOnRollback = true;
        bool        liveEnabled = false;
    };

    enum class DrainKind : uint8_t {
        U32    = 0,
        I32    = 1,
        Striped = 2,
    };

    struct DrainSpec {
        DrainKind kind = DrainKind::U32;
        void*     ptr  = nullptr;
        int       ms   = 200;
    };

    bool CheckCapacity(const char* label) const noexcept;

    Entry     m_entries[kMaxEntries]{};
    size_t    m_count = 0;
    bool      m_committed = false;
    DrainSpec m_drains[kMaxDrainCounters]{};
    size_t    m_drainCount = 0;
};

} // namespace ru::hooks
