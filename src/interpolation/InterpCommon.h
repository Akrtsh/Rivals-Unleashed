// SPDX-License-Identifier: MIT
#pragma once

#include "core/HookTransaction.h"
#include "core/SehMemory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::interp {

// SEH-guarded raw byte write for writable runtime objects (no VirtualProtect fallback).
// Uses memcpy so unaligned LinearTransform or float[16] destinations cannot fault on alignment.
inline bool SafeWriteBytesNoProtect(uintptr_t addr, const void* src, size_t size) noexcept {
    if (!src || size == 0u || !ru::seh::IsPlausibleUserRange(addr, size)) {
        return false;
    }
    __try {
        std::memcpy(reinterpret_cast<void*>(addr), src, size);
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

namespace detail {

template <typename CounterT>
inline auto MakeActiveCallGuard(CounterT& counter) noexcept {
    if constexpr (std::is_same_v<std::remove_cvref_t<CounterT>, ru::hooks::StripedCallCounter>) {
        return ru::hooks::ScopedStripedActiveCall(counter);
    } else {
        return ru::hooks::ScopedActiveCall<uint32_t>(counter);
    }
}

} // namespace detail

// Shared primary and multiple-inheritance deleting-destructor trampoline bridge.
// Cleans up SideTable/tracker state via CleanupFn before forwarding to the original primary dtor.
template <
    typename EntityT,
    auto& OrigDtorAtom,
    auto& CallCounter,
    void (*CleanupFn)(EntityT*)>
struct MiDtorBridge {
    using DtorFn = void*(__fastcall*)(EntityT*, uintptr_t);

    static void StoreOrig(void* fn) noexcept {
        OrigDtorAtom.store(reinterpret_cast<DtorFn>(fn), std::memory_order_release);
    }

    static void ClearOrig() noexcept {
        OrigDtorAtom.store(nullptr, std::memory_order_release);
    }

    static void* __fastcall Primary(EntityT* self, uintptr_t flags) {
        auto activeGuard = detail::MakeActiveCallGuard(CallCounter);
        (void)activeGuard;
        CleanupFn(self);
        const DtorFn orig = OrigDtorAtom.load(std::memory_order_acquire);
        return orig ? orig(self, flags) : nullptr;
    }

    template <size_t SubOffset>
    static void* __fastcall SubDtor(void* subSelf, uintptr_t flags) {
        auto activeGuard = detail::MakeActiveCallGuard(CallCounter);
        (void)activeGuard;
        if (!subSelf) {
            return nullptr;
        }
        auto* primarySelf = reinterpret_cast<EntityT*>(
            reinterpret_cast<uintptr_t>(subSelf) - SubOffset);
        CleanupFn(primarySelf);
        const DtorFn orig = OrigDtorAtom.load(std::memory_order_acquire);
        return orig ? orig(primarySelf, flags) : nullptr;
    }
};

// Shared SideTable + DualPassUpdater membership query and unregister helpers.
struct DualPassSideTableReg {
    template <typename EntityT, typename StateT, typename PredFn>
    static bool IsInstanceActive(
        ru::SideTable<EntityT, StateT>& states,
        const EntityT* self,
        PredFn&& pred) noexcept {
        bool active = false;
        (void)states.WithFoundConst(self, [&](const StateT& st) {
            active = pred(st);
        });
        return active;
    }

    template <typename EntityT, typename StateT, typename UpdaterT, typename ResetFn>
    static void Unregister(
        ru::SideTable<EntityT, StateT>& states,
        UpdaterT* updater,
        EntityT* self,
        ResetFn&& resetFields) noexcept {
        bool exists = false;
        (void)states.WithFoundConst(self, [&exists](const StateT&) {
            exists = true;
        });
        if (!exists) {
            return;
        }
        fb::UpdaterSrwLockGuard guard(UpdaterT::lock());
        fb::Updater* registeredUpdater = nullptr;
        bool wasRegistered = false;
        const bool found = states.WithFoundMut(self, [&](StateT& st) {
            wasRegistered = st.registeredInUpdater.load(std::memory_order_relaxed);
            registeredUpdater = st.registeredUpdater;
            st.registeredUpdater = nullptr;
            st.registeredInUpdater.store(false, std::memory_order_release);
            resetFields(st);
        });
        if (found && wasRegistered &&
            updater != nullptr &&
            registeredUpdater == static_cast<fb::Updater*>(updater)) {
            updater->removeInstance(self);
        }
    }
};

} // namespace ru::interp
