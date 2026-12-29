// SPDX-License-Identifier: MIT
#include "core/HookTransaction.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SehMemory.h"

#include <windows.h>

#include <cstring>

namespace ru::hooks {

bool VerifyFunctionPdataContaining(
    uintptr_t siteAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    const char* label,
    bool exactEnd) noexcept {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(static_cast<DWORD64>(siteAddr), &imageBase, nullptr);
    if (!rf || imageBase == 0) {
        ru::log::Warn(
            "%s: .pdata entry missing @ 0x%llX.",
            label ? label : "HookVerify",
            static_cast<unsigned long long>(siteAddr));
        return false;
    }
    const uintptr_t actualStart = static_cast<uintptr_t>(imageBase) + rf->BeginAddress;
    const uintptr_t actualEnd   = static_cast<uintptr_t>(imageBase) + rf->EndAddress;
    const bool endOk = exactEnd ? (actualEnd == expectedEnd) : (actualEnd >= expectedEnd);
    if (actualStart != expectedBegin || !endOk) {
        ru::log::Warn(
            "%s: .pdata mismatch (got 0x%llX..0x%llX, expected 0x%llX..%s0x%llX).",
            label ? label : "HookVerify",
            static_cast<unsigned long long>(actualStart),
            static_cast<unsigned long long>(actualEnd),
            static_cast<unsigned long long>(expectedBegin),
            exactEnd ? "" : ">=",
            static_cast<unsigned long long>(expectedEnd));
        return false;
    }
    return true;
}

bool VerifyFunctionPdata(
    uintptr_t fnStart,
    uintptr_t expectedEnd,
    const char* label,
    bool exactEnd) noexcept {
    return VerifyFunctionPdataContaining(fnStart, fnStart, expectedEnd, label, exactEnd);
}

bool VerifyPrologueBytes(
    uintptr_t addr,
    const uint8_t* expected,
    size_t len,
    const char* label) noexcept {
    if (expected == nullptr || len == 0) {
        return true;
    }
    if (!ru::mem::IsMemoryReadable(addr, len) ||
        std::memcmp(reinterpret_cast<const void*>(addr), expected, len) != 0) {
        ru::log::Warn(
            "%s: prologue/signature mismatch (%zu bytes) @ 0x%llX.",
            label ? label : "HookVerify",
            len,
            static_cast<unsigned long long>(addr));
        return false;
    }
    return true;
}

bool VerifyFunctionPdataAndPrologue(
    uintptr_t fnStart,
    uintptr_t expectedEnd,
    const uint8_t* expectedPrologue,
    size_t prologueLen,
    const char* label,
    bool exactEnd) noexcept {
    return VerifyFunctionPdata(fnStart, expectedEnd, label, exactEnd) &&
           VerifyPrologueBytes(fnStart, expectedPrologue, prologueLen, label);
}

template <typename Pred>
bool DrainUntil(Pred&& isZero, int maxWaitMs) noexcept {
    for (int i = 0; i < maxWaitMs && !isZero(); ++i) {
        Sleep(1);
    }
    return isZero();
}

bool DrainActiveCalls(std::atomic<uint32_t>& counter, int maxWaitMs) noexcept {
    return DrainUntil([&] { return counter.load(std::memory_order_acquire) == 0u; }, maxWaitMs);
}

bool DrainActiveCalls(std::atomic<int>& counter, int maxWaitMs) noexcept {
    return DrainUntil([&] { return counter.load(std::memory_order_acquire) <= 0; }, maxWaitMs);
}

bool DrainActiveCalls(StripedCallCounter& counter, int maxWaitMs) noexcept {
    return DrainUntil([&] { return counter.IsZero(); }, maxWaitMs);
}

bool VerifyPrologueOrChainedJmp(
    uintptr_t addr,
    const uint8_t* expected,
    size_t len,
    const char* label) noexcept {
    if (expected == nullptr || len == 0u || !ru::mem::IsMemoryReadable(addr, len)) {
        return false;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(addr);
    if (std::memcmp(bytes, expected, len) == 0) {
        return true;
    }
    // Accept an existing x64 SafetyHook JMP stub (E9 rel32 or FF 25 [rip+disp32]) when
    // another subsystem hooked the same target earlier.
    if (bytes[0] == 0xE9u || (len >= 2u && bytes[0] == 0xFFu && bytes[1] == 0x25u)) {
        return true;
    }
    ru::log::Warn(
        "HookTransaction: %s @ 0x%llX prologue mismatch (and no chained JMP stub).",
        label ? label : "<unnamed>",
        static_cast<unsigned long long>(addr));
    return false;
}

void HookTransaction::SetDrainCounter(std::atomic<uint32_t>* counter, int maxWaitMs) noexcept {
    m_drainCount = 0u;
    AddDrainCounter(counter, maxWaitMs);
}

void HookTransaction::SetDrainCounter(std::atomic<int>* counter, int maxWaitMs) noexcept {
    m_drainCount = 0u;
    AddDrainCounter(counter, maxWaitMs);
}

void HookTransaction::SetDrainCounter(StripedCallCounter* counter, int maxWaitMs) noexcept {
    m_drainCount = 0u;
    AddDrainCounter(counter, maxWaitMs);
}

void HookTransaction::AddDrainCounter(std::atomic<uint32_t>* counter, int maxWaitMs) noexcept {
    if (counter != nullptr && m_drainCount < kMaxDrainCounters) {
        m_drains[m_drainCount++] = DrainSpec{DrainKind::U32, counter, maxWaitMs};
    }
}

void HookTransaction::AddDrainCounter(std::atomic<int>* counter, int maxWaitMs) noexcept {
    if (counter != nullptr && m_drainCount < kMaxDrainCounters) {
        m_drains[m_drainCount++] = DrainSpec{DrainKind::I32, counter, maxWaitMs};
    }
}

void HookTransaction::AddDrainCounter(StripedCallCounter* counter, int maxWaitMs) noexcept {
    if (counter != nullptr && m_drainCount < kMaxDrainCounters) {
        m_drains[m_drainCount++] = DrainSpec{DrainKind::Striped, counter, maxWaitMs};
    }
}

namespace {

bool CreateDisabledInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    auto res = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(target), detour, safetyhook::InlineHook::StartDisabled);
    if (!res) {
        ru::log::Error(
            "HookTransaction: SafetyHookInline failed for %s @ 0x%llX.",
            label ? label : "<unnamed>",
            static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    return true;
}

bool CreateAndEnableInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept {
    if (!CreateDisabledInlineHook(slot, target, detour, label)) {
        return false;
    }
    if (const auto enableRes = slot->enable(); !enableRes) {
        slot->reset();
        ru::log::Error(
            "HookTransaction: SafetyHookInline enable failed for %s @ 0x%llX.",
            label ? label : "<unnamed>",
            static_cast<unsigned long long>(target));
        return false;
    }
    return true;
}

bool CreateAndEnableMidHook(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    safetyhook::MidHookFn detour,
    const char* label,
    bool hotWorker) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    auto* effectiveDetour = reinterpret_cast<safetyhook::MidHookFn>(
        ru::events::WrapMidHookIfObserved(target, reinterpret_cast<void*>(detour), label, hotWorker));
    auto res = safetyhook::MidHook::create(reinterpret_cast<void*>(target), effectiveDetour);
    if (!res) {
        ru::log::Error(
            "HookTransaction: SafetyHookMid failed for %s @ 0x%llX.",
            label ? label : "<unnamed>",
            static_cast<unsigned long long>(target));
        return false;
    }
    slot = std::move(*res);
    return true;
}

} // namespace

bool HookTransaction::CheckCapacity(const char* label) const noexcept {
    if (m_count < kMaxEntries) {
        return true;
    }
    ru::log::Error(
        "HookTransaction: capacity exceeded (%zu/%zu) while adding %s.",
        m_count,
        kMaxEntries,
        label ? label : "<unnamed>");
    return false;
}

bool HookTransaction::AddInline(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept {
    if (!CheckCapacity(label)) {
        return false;
    }
    if (!CreateDisabledInlineHook(slot, target, detour, label)) {
        return false;
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Inline;
    e.slotPtr          = &slot;
    e.target           = target;
    e.label            = label;
    e.revertOnRollback = true;
    e.liveEnabled      = false;
    return true;
}

bool HookTransaction::AddInlineVerified(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    uintptr_t expectedEnd,
    const uint8_t* prologue,
    size_t prologueLen,
    void* detour,
    const char* label,
    bool exactEnd) noexcept {
    if (!VerifyFunctionPdataAndPrologue(target, expectedEnd, prologue, prologueLen, label, exactEnd)) {
        return false;
    }
    return AddInline(slot, target, detour, label);
}

bool HookTransaction::AddMid(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    safetyhook::MidHookFn detour,
    const char* label,
    bool hotWorker) noexcept {
    if (!CheckCapacity(label)) {
        return false;
    }
    if (!CreateAndEnableMidHook(slot, target, detour, label, hotWorker)) {
        return false;
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Mid;
    e.slotPtr          = &slot;
    e.target           = target;
    e.label            = label;
    e.revertOnRollback = true;
    e.liveEnabled      = true;
    return true;
}

bool HookTransaction::AddMidVerified(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    const uint8_t* expectedBytes,
    size_t expectedLen,
    safetyhook::MidHookFn detour,
    const char* label,
    bool hotWorker) noexcept {
    if (!VerifyPrologueBytes(target, expectedBytes, expectedLen, label)) {
        return false;
    }
    return AddMid(slot, target, detour, label, hotWorker);
}

bool HookTransaction::AddMidInFunctionVerified(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    uintptr_t funcBegin,
    uintptr_t funcEnd,
    const uint8_t* expectedBytes,
    size_t expectedLen,
    safetyhook::MidHookFn detour,
    const char* label,
    bool exactEnd,
    bool hotWorker) noexcept {
    if (!VerifyFunctionPdataContaining(target, funcBegin, funcEnd, label, exactEnd) ||
        !VerifyPrologueBytes(target, expectedBytes, expectedLen, label)) {
        return false;
    }
    return AddMid(slot, target, detour, label, hotWorker);
}

bool VerifyTargetTable(const VerifyTargetSpec* specs, size_t count) noexcept {
    if (specs == nullptr && count > 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const VerifyTargetSpec& s = specs[i];
        if (s.funcEnd != 0u) {
            const uintptr_t begin = (s.funcBegin != 0u) ? s.funcBegin : s.addr;
            if (!VerifyFunctionPdataContaining(s.addr, begin, s.funcEnd, s.label, s.exactEnd)) {
                return false;
            }
        }
        if (s.sig != nullptr && s.sigLen > 0u) {
            const bool ok = s.allowChainedJmp
                ? VerifyPrologueOrChainedJmp(s.addr, s.sig, s.sigLen, s.label)
                : VerifyPrologueBytes(s.addr, s.sig, s.sigLen, s.label);
            if (!ok) {
                return false;
            }
        }
    }
    return true;
}

bool HookTransaction::AddInlineTable(const InlineHookSpec* specs, size_t count) noexcept {
    if (specs == nullptr && count > 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const InlineHookSpec& s = specs[i];
        if (!s.slot) {
            return false;
        }
        const bool ok = (s.expectedEnd != 0u)
            ? AddInlineVerified(*s.slot, s.target, s.expectedEnd, s.sig, s.sigLen, s.detour, s.label, s.exactEnd)
            : (VerifyPrologueBytes(s.target, s.sig, s.sigLen, s.label) && AddInline(*s.slot, s.target, s.detour, s.label));
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool HookTransaction::AddMidTable(const MidHookSpec* specs, size_t count) noexcept {
    if (specs == nullptr && count > 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const MidHookSpec& s = specs[i];
        if (!s.slot) {
            return false;
        }
        const bool ok = (s.funcEnd != 0u)
            ? AddMidInFunctionVerified(
                  *s.slot,
                  s.target,
                  (s.funcBegin != 0u) ? s.funcBegin : s.target,
                  s.funcEnd,
                  s.sig,
                  s.sigLen,
                  s.detour,
                  s.label,
                  s.exactEnd,
                  s.hotWorker)
            : AddMidVerified(*s.slot, s.target, s.sig, s.sigLen, s.detour, s.label, s.hotWorker);
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool HookTransaction::AddBytePatchTable(const BytePatchSpec* specs, size_t count) noexcept {
    if (specs == nullptr && count > 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const BytePatchSpec& s = specs[i];
        if (!AddBytePatchVerified(s.addr, s.expected, s.replacement, s.size, s.label)) {
            return false;
        }
    }
    return true;
}

bool HookTransaction::AddVtablePatchTable(const VtablePatchSpec* specs, size_t count) noexcept {
    if (specs == nullptr && count > 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const VtablePatchSpec& s = specs[i];
        if (!AddVtablePatchVerified(s.slotAddr, s.expectedFunc, s.newFunc, s.outOrig, s.label, s.outOrigAtomic)) {
            return false;
        }
    }
    return true;
}

bool HookTransaction::AddVtablePatch(
    uintptr_t slotAddr,
    void* newFunc,
    void** outOrig,
    const char* label) noexcept {
    return AddVtablePatchVerified(slotAddr, 0u, newFunc, outOrig, label, nullptr);
}

bool HookTransaction::AddVtablePatchVerified(
    uintptr_t slotAddr,
    uintptr_t expectedFunc,
    void* newFunc,
    void** outOrig,
    const char* label,
    std::atomic<void*>* outOrigAtomic) noexcept {
    if (!CheckCapacity(label) || slotAddr == 0 || newFunc == nullptr) {
        return false;
    }
    // Pre-publish original pointer before the atomic vtable swap so concurrent
    // threads entering the detour immediately observe a valid chain target.
    void* prevAtomicVal = nullptr;
    uintptr_t prePublishTarget = expectedFunc;
    if (outOrigAtomic != nullptr && prePublishTarget == 0u) {
        uintptr_t currentSlot = 0u;
        if (ru::seh::SafeReadPtr(slotAddr, currentSlot) &&
            currentSlot != 0u &&
            reinterpret_cast<void*>(currentSlot) != newFunc) {
            prePublishTarget = currentSlot;
        }
    }
    const bool preStoredAtomic = (outOrigAtomic != nullptr && prePublishTarget != 0u);
    if (preStoredAtomic) {
        prevAtomicVal = outOrigAtomic->load(std::memory_order_acquire);
        if (prevAtomicVal == nullptr) {
            outOrigAtomic->store(reinterpret_cast<void*>(prePublishTarget), std::memory_order_release);
        }
    }
    void* prev = nullptr;
    const bool ok = (expectedFunc != 0u)
        ? ru::mem::PatchVtableSlotVerified(slotAddr, expectedFunc, newFunc, &prev, label)
        : ru::mem::PatchVtableSlot(slotAddr, newFunc, &prev);
    if (!ok) {
        if (preStoredAtomic && prevAtomicVal == nullptr) {
            outOrigAtomic->store(nullptr, std::memory_order_release);
        }
        if (expectedFunc == 0u) {
            ru::log::Error(
                "HookTransaction: PatchVtableSlot failed for %s @ 0x%llX.",
                label ? label : "<unnamed>",
                static_cast<unsigned long long>(slotAddr));
        }
        return false;
    }
    const bool swapped = (prev != nullptr && prev != newFunc);
    if (swapped) {
        if (outOrig != nullptr) {
            *outOrig = prev;
        }
        if (outOrigAtomic != nullptr) {
            outOrigAtomic->store(prev, std::memory_order_release);
        }
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Vtable;
    e.target           = slotAddr;
    e.origPtr          = prev;
    e.outOrigPtr       = swapped ? outOrig : nullptr;
    e.outOrigAtomic    = swapped ? outOrigAtomic : nullptr;
    e.label            = label;
    e.revertOnRollback = swapped;
    e.liveEnabled      = swapped;
    return true;
}

bool HookTransaction::AddBytePatchVerified(
    uintptr_t addr,
    const void* expected,
    const void* replacement,
    size_t size,
    const char* label) noexcept {
    if (!CheckCapacity(label)) {
        return false;
    }
    if (addr == 0 || expected == nullptr || replacement == nullptr ||
        size == 0 || size > sizeof(Entry::origBytes)) {
        return false;
    }
    uint8_t curBytes[32]{};
    if (ru::mem::IsMemoryReadable(addr, size)) {
        std::memcpy(curBytes, reinterpret_cast<const void*>(addr), size);
    }
    const bool alreadyPatched = (std::memcmp(curBytes, replacement, size) == 0);
    if (!ru::mem::PatchBytesVerified(addr, expected, replacement, size, label)) {
        return false;
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Bytes;
    e.target           = addr;
    e.byteLen          = size;
    e.revertOnRollback = !alreadyPatched;
    std::memcpy(e.origBytes, expected, size);
    return true;
}

void HookTransaction::Commit() noexcept {
    if (m_committed) {
        return;
    }
    // Enable all staged inline hooks together at commit time.
    for (size_t i = 0; i < m_count; ++i) {
        Entry& e = m_entries[i];
        if (e.kind == Kind::Inline && !e.liveEnabled) {
            auto* slot = static_cast<ru::NoDestruct<SafetyHookInline>*>(e.slotPtr);
            if (slot == nullptr || !**slot) {
                Rollback();
                return;
            }
            if (const auto enableRes = (*slot)->enable(); !enableRes) {
                ru::log::Error(
                    "HookTransaction: SafetyHookInline enable failed on Commit for %s @ 0x%llX; rolling back.",
                    e.label ? e.label : "<unnamed>",
                    static_cast<unsigned long long>(e.target));
                Rollback();
                return;
            }
            e.liveEnabled = true;
        }
    }
    m_committed = true;
    for (size_t i = 0; i < m_count; ++i) {
        const Entry& e = m_entries[i];
        switch (e.kind) {
            case Kind::Inline:
                ru::events::NotifyHookInstalled(0u, e.target, e.label);
                break;
            case Kind::Mid:
                ru::events::NotifyHookInstalled(1u, e.target, e.label);
                break;
            case Kind::Vtable:
                ru::events::NotifyHookInstalled(2u, e.target, e.label);
                break;
            case Kind::Bytes:
                break;
        }
    }
}

void HookTransaction::Rollback() noexcept {
    bool anyLiveHookDisabled = false;
    for (size_t idx = m_count; idx > 0; --idx) {
        const Entry& e = m_entries[idx - 1u];
        if (!e.revertOnRollback) {
            continue;
        }
        switch (e.kind) {
            case Kind::Inline: {
                auto* slot = static_cast<ru::NoDestruct<SafetyHookInline>*>(e.slotPtr);
                if (slot != nullptr && **slot && e.liveEnabled) {
                    (*slot)->disable();
                    anyLiveHookDisabled = true;
                }
                break;
            }
            case Kind::Mid: {
                auto* slot = static_cast<ru::NoDestruct<SafetyHookMid>*>(e.slotPtr);
                if (slot != nullptr && **slot) {
                    (*slot)->disable();
                    anyLiveHookDisabled = true;
                }
                break;
            }
            case Kind::Vtable: {
                if (e.target != 0 && e.origPtr != nullptr) {
                    (void)ru::mem::PatchVtableSlot(e.target, e.origPtr, nullptr);
                    if (e.outOrigPtr != nullptr) {
                        *e.outOrigPtr = nullptr;
                    }
                    anyLiveHookDisabled = true;
                }
                break;
            }
            case Kind::Bytes: {
                if (e.target != 0 && e.byteLen > 0) {
                    (void)ru::mem::PatchBytes(e.target, e.origBytes, e.byteLen);
                }
                break;
            }
        }
    }

    bool drained = true;
    if (anyLiveHookDisabled) {
        if (m_drainCount == 0u) {
            // No drain counter was bound for live hooks; retain disabled trampolines safely
            // rather than freeing executable memory that another thread may still be inside.
            drained = false;
        } else {
            for (size_t i = 0u; i < m_drainCount; ++i) {
                const DrainSpec& d = m_drains[i];
                bool ok = true;
                if (d.kind == DrainKind::U32) {
                    ok = DrainActiveCalls(*static_cast<std::atomic<uint32_t>*>(d.ptr), d.ms);
                } else if (d.kind == DrainKind::I32) {
                    ok = DrainActiveCalls(*static_cast<std::atomic<int>*>(d.ptr), d.ms);
                } else {
                    ok = DrainActiveCalls(*static_cast<StripedCallCounter*>(d.ptr), d.ms);
                }
                if (!ok) {
                    drained = false;
                }
            }
            if (!drained) {
                ru::log::Warn("HookTransaction: rollback drain timed out; retaining disabled trampolines.");
            }
        }
    }

    while (m_count > 0) {
        const Entry& e = m_entries[--m_count];
        if (!e.revertOnRollback) {
            continue;
        }
        // Staged inline hooks that were never enabled can always be reset safely.
        const bool safeToReset = drained || (e.kind == Kind::Inline && !e.liveEnabled);
        if (!safeToReset) {
            continue;
        }
        if (e.kind == Kind::Inline) {
            auto* slot = static_cast<ru::NoDestruct<SafetyHookInline>*>(e.slotPtr);
            if (slot != nullptr && **slot) {
                (*slot)->reset();
            }
        } else if (e.kind == Kind::Mid) {
            auto* slot = static_cast<ru::NoDestruct<SafetyHookMid>*>(e.slotPtr);
            if (slot != nullptr && **slot) {
                (*slot)->reset();
            }
        } else if (e.kind == Kind::Vtable && e.outOrigAtomic != nullptr) {
            e.outOrigAtomic->store(nullptr, std::memory_order_release);
        }
    }
}

bool InstallInlineHook(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept {
    if (!CreateAndEnableInlineHook(slot, target, detour, label)) {
        return false;
    }
    ru::events::NotifyHookInstalled(0u, target, label);
    return true;
}

bool InstallInlineHookVerified(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    uintptr_t expectedEnd,
    const uint8_t* prologue,
    size_t prologueLen,
    void* detour,
    const char* label,
    bool exactEnd) noexcept {
    if (!VerifyFunctionPdataAndPrologue(target, expectedEnd, prologue, prologueLen, label, exactEnd)) {
        return false;
    }
    return InstallInlineHook(slot, target, detour, label);
}

bool InstallMidHook(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    safetyhook::MidHookFn detour,
    const char* label,
    bool hotWorker) noexcept {
    if (!CreateAndEnableMidHook(slot, target, detour, label, hotWorker)) {
        return false;
    }
    ru::events::NotifyHookInstalled(1u, target, label);
    return true;
}

size_t InstallInlineHookTable(const InlineHookSpec* specs, size_t count) noexcept {
    if (specs == nullptr || count == 0u) {
        return 0u;
    }
    size_t installed = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const InlineHookSpec& s = specs[i];
        if (!s.slot) {
            continue;
        }
        const bool ok = (s.expectedEnd != 0u)
            ? InstallInlineHookVerified(*s.slot, s.target, s.expectedEnd, s.sig, s.sigLen, s.detour, s.label, s.exactEnd)
            : (VerifyPrologueBytes(s.target, s.sig, s.sigLen, s.label) && InstallInlineHook(*s.slot, s.target, s.detour, s.label));
        if (ok) {
            ++installed;
        }
    }
    return installed;
}

size_t InstallMidHookTable(const MidHookSpec* specs, size_t count) noexcept {
    if (specs == nullptr || count == 0u) {
        return 0u;
    }
    size_t installed = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const MidHookSpec& s = specs[i];
        if (!s.slot) {
            continue;
        }
        const bool pdataOk = (s.funcEnd == 0u) ||
            VerifyFunctionPdataContaining(
                s.target,
                (s.funcBegin != 0u) ? s.funcBegin : s.target,
                s.funcEnd,
                s.label,
                s.exactEnd);
        if (pdataOk &&
            VerifyPrologueBytes(s.target, s.sig, s.sigLen, s.label) &&
            InstallMidHook(*s.slot, s.target, s.detour, s.label, s.hotWorker)) {
            ++installed;
        }
    }
    return installed;
}

} // namespace ru::hooks
