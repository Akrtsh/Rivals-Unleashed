// SPDX-License-Identifier: MIT
#include "core/HookTransaction.h"

#include "core/Callbacks.h"
#include "core/Logger.h"
#include "core/Memory.h"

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

bool DrainActiveCalls(std::atomic<uint32_t>& counter, int maxWaitMs) noexcept {
    for (int i = 0; i < maxWaitMs && counter.load(std::memory_order_acquire) != 0u; ++i) {
        Sleep(1);
    }
    return counter.load(std::memory_order_acquire) == 0u;
}

bool DrainActiveCalls(std::atomic<int>& counter, int maxWaitMs) noexcept {
    for (int i = 0; i < maxWaitMs && counter.load(std::memory_order_acquire) > 0; ++i) {
        Sleep(1);
    }
    return counter.load(std::memory_order_acquire) <= 0;
}

bool DrainActiveCalls(StripedCallCounter& counter, int maxWaitMs) noexcept {
    for (int i = 0; i < maxWaitMs && !counter.IsZero(); ++i) {
        Sleep(1);
    }
    return counter.IsZero();
}

void HookTransaction::SetDrainCounter(std::atomic<uint32_t>* counter, int maxWaitMs) noexcept {
    m_drainU32     = counter;
    m_drainI32     = nullptr;
    m_drainStriped = nullptr;
    m_drainMs      = maxWaitMs;
}

void HookTransaction::SetDrainCounter(std::atomic<int>* counter, int maxWaitMs) noexcept {
    m_drainI32     = counter;
    m_drainU32     = nullptr;
    m_drainStriped = nullptr;
    m_drainMs      = maxWaitMs;
}

void HookTransaction::SetDrainCounter(StripedCallCounter* counter, int maxWaitMs) noexcept {
    m_drainStriped = counter;
    m_drainU32     = nullptr;
    m_drainI32     = nullptr;
    m_drainMs      = maxWaitMs;
}

namespace {

bool CreateAndEnableInlineHook(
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
    const char* label) noexcept {
    if (target == 0 || detour == nullptr) {
        return false;
    }
    auto* effectiveDetour = reinterpret_cast<safetyhook::MidHookFn>(
        ru::events::WrapMidHookIfObserved(target, reinterpret_cast<void*>(detour), label));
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

bool HookTransaction::AddInline(
    ru::NoDestruct<SafetyHookInline>& slot,
    uintptr_t target,
    void* detour,
    const char* label) noexcept {
    if (m_count >= kMaxEntries) {
        ru::log::Error(
            "HookTransaction: capacity exceeded (%zu/%zu) while adding %s.",
            m_count,
            kMaxEntries,
            label ? label : "<unnamed>");
        return false;
    }
    if (!CreateAndEnableInlineHook(slot, target, detour, label)) {
        return false;
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Inline;
    e.slotPtr          = &slot;
    e.target           = target;
    e.label            = label;
    e.revertOnRollback = true;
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
    const char* label) noexcept {
    if (m_count >= kMaxEntries) {
        ru::log::Error(
            "HookTransaction: capacity exceeded (%zu/%zu) while adding %s.",
            m_count,
            kMaxEntries,
            label ? label : "<unnamed>");
        return false;
    }
    if (!CreateAndEnableMidHook(slot, target, detour, label)) {
        return false;
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Mid;
    e.slotPtr          = &slot;
    e.target           = target;
    e.label            = label;
    e.revertOnRollback = true;
    return true;
}

bool HookTransaction::AddMidVerified(
    ru::NoDestruct<SafetyHookMid>& slot,
    uintptr_t target,
    const uint8_t* expectedBytes,
    size_t expectedLen,
    safetyhook::MidHookFn detour,
    const char* label) noexcept {
    if (!VerifyPrologueBytes(target, expectedBytes, expectedLen, label)) {
        return false;
    }
    return AddMid(slot, target, detour, label);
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
    bool exactEnd) noexcept {
    if (!VerifyFunctionPdataContaining(target, funcBegin, funcEnd, label, exactEnd) ||
        !VerifyPrologueBytes(target, expectedBytes, expectedLen, label)) {
        return false;
    }
    return AddMid(slot, target, detour, label);
}

bool HookTransaction::AddInlineTable(const InlineHookSpec* specs, size_t count) noexcept {
    if (specs == nullptr && count > 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const InlineHookSpec& s = specs[i];
        if (!s.slot ||
            !AddInlineVerified(*s.slot, s.target, s.expectedEnd, s.sig, s.sigLen, s.detour, s.label, s.exactEnd)) {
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
        if (!s.slot ||
            !AddMidInFunctionVerified(
                *s.slot, s.target, s.funcBegin, s.funcEnd, s.sig, s.sigLen, s.detour, s.label, s.exactEnd)) {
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
        if (s.expectedFunc != 0u) {
            if (!AddVtablePatchVerified(s.slotAddr, s.expectedFunc, s.newFunc, s.outOrig, s.label)) {
                return false;
            }
        } else {
            if (!AddVtablePatch(s.slotAddr, s.newFunc, s.outOrig, s.label)) {
                return false;
            }
        }
    }
    return true;
}

bool HookTransaction::AddVtablePatch(
    uintptr_t slotAddr,
    void* newFunc,
    void** outOrig,
    const char* label) noexcept {
    return AddVtablePatchVerified(slotAddr, 0u, newFunc, outOrig, label);
}

bool HookTransaction::AddVtablePatchVerified(
    uintptr_t slotAddr,
    uintptr_t expectedFunc,
    void* newFunc,
    void** outOrig,
    const char* label) noexcept {
    if (m_count >= kMaxEntries) {
        ru::log::Error(
            "HookTransaction: capacity exceeded (%zu/%zu) while adding %s.",
            m_count,
            kMaxEntries,
            label ? label : "<unnamed>");
        return false;
    }
    if (slotAddr == 0 || newFunc == nullptr) {
        return false;
    }
    void* prev = nullptr;
    const bool ok = (expectedFunc != 0u)
        ? ru::mem::PatchVtableSlotVerified(slotAddr, expectedFunc, newFunc, &prev, label)
        : ru::mem::PatchVtableSlot(slotAddr, newFunc, &prev);
    if (!ok) {
        if (expectedFunc == 0u) {
            ru::log::Error(
                "HookTransaction: PatchVtableSlot failed for %s @ 0x%llX.",
                label ? label : "<unnamed>",
                static_cast<unsigned long long>(slotAddr));
        }
        return false;
    }
    if (outOrig != nullptr && prev != nullptr && prev != newFunc) {
        *outOrig = prev;
    }
    Entry& e = m_entries[m_count++];
    e.kind             = Kind::Vtable;
    e.target           = slotAddr;
    e.origPtr          = prev;
    e.label            = label;
    e.revertOnRollback = (prev != nullptr && prev != newFunc);
    return true;
}

bool HookTransaction::AddBytePatchVerified(
    uintptr_t addr,
    const void* expected,
    const void* replacement,
    size_t size,
    const char* label) noexcept {
    if (m_count >= kMaxEntries) {
        ru::log::Error(
            "HookTransaction: capacity exceeded (%zu/%zu) while adding %s.",
            m_count,
            kMaxEntries,
            label ? label : "<unnamed>");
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
    bool anyHookReset = false;
    for (size_t idx = m_count; idx > 0; --idx) {
        const Entry& e = m_entries[idx - 1u];
        if (!e.revertOnRollback) {
            continue;
        }
        switch (e.kind) {
            case Kind::Inline: {
                auto* slot = static_cast<ru::NoDestruct<SafetyHookInline>*>(e.slotPtr);
                if (slot != nullptr && **slot) {
                    (*slot)->disable();
                    anyHookReset = true;
                }
                break;
            }
            case Kind::Mid: {
                auto* slot = static_cast<ru::NoDestruct<SafetyHookMid>*>(e.slotPtr);
                if (slot != nullptr && **slot) {
                    (*slot)->disable();
                    anyHookReset = true;
                }
                break;
            }
            case Kind::Vtable: {
                if (e.target != 0 && e.origPtr != nullptr) {
                    (void)ru::mem::PatchVtableSlot(e.target, e.origPtr, nullptr);
                    anyHookReset = true;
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
    if (anyHookReset) {
        if (m_drainU32 != nullptr) {
            drained = DrainActiveCalls(*m_drainU32, m_drainMs);
        } else if (m_drainI32 != nullptr) {
            drained = DrainActiveCalls(*m_drainI32, m_drainMs);
        } else if (m_drainStriped != nullptr) {
            drained = DrainActiveCalls(*m_drainStriped, m_drainMs);
        }
        if (!drained) {
            ru::log::Warn(
                "HookTransaction: rollback drain timed out after %d ms; retaining disabled trampolines.",
                m_drainMs);
        }
    }

    while (m_count > 0) {
        const Entry& e = m_entries[--m_count];
        if (!e.revertOnRollback || !drained) {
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
    const char* label) noexcept {
    if (!CreateAndEnableMidHook(slot, target, detour, label)) {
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
        if (s.slot &&
            InstallInlineHookVerified(*s.slot, s.target, s.expectedEnd, s.sig, s.sigLen, s.detour, s.label, s.exactEnd)) {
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
        if (s.slot &&
            VerifyFunctionPdataContaining(s.target, s.funcBegin, s.funcEnd, s.label, s.exactEnd) &&
            VerifyPrologueBytes(s.target, s.sig, s.sigLen, s.label) &&
            InstallMidHook(*s.slot, s.target, s.detour, s.label)) {
            ++installed;
        }
    }
    return installed;
}

} // namespace ru::hooks
