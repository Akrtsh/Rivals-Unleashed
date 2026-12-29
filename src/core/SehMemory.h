// SPDX-License-Identifier: MIT
#pragma once

#include "core/Memory.h"

#include <excpt.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::seh {

inline constexpr uintptr_t kMinUserAddr = 0x10000ULL;
inline constexpr uintptr_t kMaxUserAddr = 0x00007FFFFFFEFFFFULL;

// Validates that an address lies in canonical Win64 user-mode virtual address space
// (above the 64 KiB null guard page and below the kernel boundary).
constexpr bool IsPlausibleUserPtr(uintptr_t addr) noexcept {
    return addr >= kMinUserAddr && addr <= kMaxUserAddr;
}

constexpr bool IsPlausibleUserRange(uintptr_t addr, size_t size) noexcept {
    return IsPlausibleUserPtr(addr) && size <= (kMaxUserAddr - addr + 1u);
}

constexpr bool IsPlausibleAlignedPtr(uintptr_t addr, size_t alignment) noexcept {
    return IsPlausibleUserPtr(addr) && (alignment <= 1u || (addr & (alignment - 1u)) == 0u);
}

// Per-site atomic SEH fault record (trivially destructible; safe in static/global storage).
struct FaultSite {
    const char*           name = nullptr;
    std::atomic<uint32_t> count{0};
    std::atomic<uint32_t> lastCode{0};
    std::atomic<bool>     registered{false};
    std::atomic<bool>     loggedOnce{false};
};

// Lock-free, zero-allocation SEH filter helper. Increments site.count, stores exceptionCode,
// registers site on first hit, and returns EXCEPTION_EXECUTE_HANDLER (1).
int RecordFaultFilter(FaultSite& site, unsigned long exceptionCode) noexcept;

// Logs a warning at most once for `site` if at least one fault occurred.
// Safe to call from normal threads outside module locks (not from HangDebugger or audio DSP threads).
void ReportFaultOnce(FaultSite& site) noexcept;

// Emits a summary warning line at shutdown for every FaultSite that recorded >= 1 fault.
void DumpFaultSummary() noexcept;

// Zero-syscall, SEH-guarded scalar & string readers (trivially destructible locals only).
bool SafeReadPtr(uintptr_t addr, uintptr_t& out) noexcept;
bool SafeReadU8(uintptr_t addr, uint8_t& out) noexcept;
bool SafeReadU16(uintptr_t addr, uint16_t& out) noexcept;
bool SafeReadI32(uintptr_t addr, int32_t& out) noexcept;
bool SafeReadU32(uintptr_t addr, uint32_t& out) noexcept;
bool SafeReadU64(uintptr_t addr, uint64_t& out) noexcept;
bool SafeReadF32(uintptr_t addr, float& out) noexcept;
bool SafeReadF64(uintptr_t addr, double& out) noexcept;
bool SafeReadBytes(uintptr_t addr, void* dst, size_t size) noexcept;
bool SafeReadCStr(uintptr_t ptrAddr, const char*& outStr, size_t maxLen = 256u) noexcept;
bool SafeReadCStrCopy(uintptr_t ptrAddr, char* dst, size_t dstSize) noexcept;
bool SafeWriteU8(uintptr_t addr, uint8_t val) noexcept;

// SEH-guarded readable-range touch probe (reads first/last byte and each 4 KiB page boundary).
__declspec(noinline) inline bool SafeTouchSpan(uintptr_t addr, size_t byteCount, FaultSite* fault = nullptr) noexcept {
    if (byteCount == 0u) {
        return IsPlausibleUserPtr(addr);
    }
    if (!IsPlausibleUserRange(addr, byteCount)) {
        return false;
    }
    __try {
        const volatile auto* p = reinterpret_cast<const volatile uint8_t*>(addr);
        (void)p[0];
        for (size_t off = 4096u; off < byteCount; off += 4096u) {
            (void)p[off];
        }
        (void)p[byteCount - 1u];
        return true;
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        return false;
    }
}

// SEH-guarded scalar/POD read with optional per-site fault tracking.
template <typename T>
__declspec(noinline) bool SafeRead(uintptr_t addr, T& out, FaultSite* fault = nullptr) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "SafeRead requires trivially copyable types");
    if (!IsPlausibleUserRange(addr, sizeof(T))) {
        return false;
    }
    __try {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
        return true;
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        return false;
    }
}

// SEH-guarded contiguous POD array copy with overflow check and optional fault tracking.
template <typename T>
__declspec(noinline) bool SafeReadArray(uintptr_t addr, T* dst, size_t count, FaultSite* fault = nullptr) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "SafeReadArray requires trivially copyable types");
    if (!dst || count == 0u || count > (SIZE_MAX / sizeof(T))) {
        return false;
    }
    const size_t bytes = count * sizeof(T);
    if (!IsPlausibleUserRange(addr, bytes)) {
        return false;
    }
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(addr), bytes);
        return true;
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        return false;
    }
}

// SEH-guarded scalar/POD write with optional fault tracking (no VirtualProtect fallback).
template <typename T>
__declspec(noinline) bool SafeWrite(uintptr_t addr, const T& value, FaultSite* fault = nullptr) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "SafeWrite requires trivially copyable types");
    if (!IsPlausibleUserRange(addr, sizeof(T))) {
        return false;
    }
    __try {
        std::memcpy(reinterpret_cast<void*>(addr), &value, sizeof(T));
        return true;
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        return false;
    }
}

// SEH-guarded vtable slot read: reads *[objAddr] as vtable, then *[vtbl + slotByteOffset].
__declspec(noinline) inline bool SafeReadVtableSlot(
    uintptr_t objAddr,
    uintptr_t slotByteOffset,
    uintptr_t& outFnAddr,
    FaultSite* fault = nullptr) noexcept {
    outFnAddr = 0u;
    if (!IsPlausibleUserPtr(objAddr)) {
        return false;
    }
    __try {
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(objAddr);
        if (!IsPlausibleUserPtr(vt)) {
            return false;
        }
        const uintptr_t fn = *reinterpret_cast<const uintptr_t*>(vt + slotByteOffset);
        if (!IsPlausibleUserPtr(fn)) {
            return false;
        }
        outFnAddr = fn;
        return true;
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        outFnAddr = 0u;
        return false;
    }
}

// SEH-guarded invocation helpers. `fn` must be trivially destructible (capture only pointers,
// references, or scalars) so MSVC SEH requires no C++ unwind objects in the __try frame.
template <typename Fn>
__declspec(noinline) bool TryCall(FaultSite* fault, Fn&& fn) noexcept {
    __try {
        if constexpr (std::is_same_v<decltype(fn()), bool>) {
            return fn();
        } else {
            fn();
            return true;
        }
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        return false;
    }
}

template <typename R, typename Fn>
__declspec(noinline) R TryCallResult(FaultSite* fault, R fallback, Fn&& fn) noexcept {
    __try {
        return fn();
    } __except (fault ? RecordFaultFilter(*fault, GetExceptionCode()) : 1) {
        return fallback;
    }
}

// SEH-guarded scalar write for writable runtime objects ONLY (no VirtualProtect fallback).
// Returns false on access violation so a bad pointer never corrupts read-only data or code.
template <typename T>
bool WriteFieldSafeNoProtect(uintptr_t fieldAddr, const T& value) noexcept {
    return SafeWrite<T>(fieldAddr, value);
}

// SEH-guarded scalar write for EBX / blueprint asset patching, with VirtualProtect fallback
// when an asset partition page is read-only. Do NOT use on runtime heap/stack objects.
template <typename T>
void WriteFieldSafe(uintptr_t fieldAddr, const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "WriteFieldSafe requires trivially copyable types");
    constexpr unsigned long kExceptionAccessViolation = 0xC0000005UL;
    if (!IsPlausibleUserRange(fieldAddr, sizeof(T))) {
        return;
    }
    bool wroteDirect = false;
    unsigned long exCode = 0;
    __try {
        *reinterpret_cast<T*>(fieldAddr) = value;
        wroteDirect = true;
    } __except ((exCode = GetExceptionCode()), 1 /* EXCEPTION_EXECUTE_HANDLER */) {
        wroteDirect = false;
    }
    if (!wroteDirect && exCode == kExceptionAccessViolation) {
        (void)ru::mem::PatchBytes(fieldAddr, &value, sizeof(T));
    }
}

} // namespace ru::seh
