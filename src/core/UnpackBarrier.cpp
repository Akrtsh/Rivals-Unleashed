// SPDX-License-Identifier: MIT
#include "core/UnpackBarrier.h"

#include "core/Locks.h"
#include "core/Logger.h"
#include "core/Memory.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <iterator>

namespace ru::unpack {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 .rdata bounds and IAT slots.
constexpr uintptr_t kRdataStart           = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd             = 0x1419F1000ULL;
constexpr uintptr_t kIatMsvcrInitTerm     = 0x1413AA6B0ULL;
constexpr uintptr_t kIatMsvcrGetMainArgs  = 0x1413AA670ULL;
constexpr uintptr_t kIatKernelGetCmdLineA = 0x1413AA1F8ULL;

using FnInitTerm        = void(__cdecl*)(void* pfbegin, void* pfend);
using FnGetMainArgs     = int(__cdecl*)(int*, char***, char***, int, void*);
using FnGetCommandLineA = LPSTR(WINAPI*)();

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend);
int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo);
LPSTR WINAPI Hooked_GetCommandLineA();

struct IatHookSpec {
    const wchar_t* moduleName;
    uintptr_t      slotAddr;
    void*          detour;
};

const IatHookSpec kIatHooks[3] = {
    { L"MSVCR110.dll", kIatMsvcrInitTerm,     reinterpret_cast<void*>(&Hooked_InitTerm)        },
    { L"MSVCR110.dll", kIatMsvcrGetMainArgs,  reinterpret_cast<void*>(&Hooked_GetMainArgs)     },
    { L"KERNEL32.dll", kIatKernelGetCmdLineA, reinterpret_cast<void*>(&Hooked_GetCommandLineA) },
};

SRWLOCK                    g_iatLock = SRWLOCK_INIT;
SRWLOCK                    g_watchdogLock = SRWLOCK_INIT;
INIT_ONCE                  g_readyOnce = INIT_ONCE_STATIC_INIT;
std::atomic<ReadyCallback> g_onReady{nullptr};
std::atomic<const char*>   g_logTag{"UnpackBarrier"};
std::atomic<bool>          g_readyFired{false};
std::atomic<bool>          g_iatClosed{false};
std::atomic<int>           g_armedIatCount{0};
std::atomic<void*>         g_iatOrig[3]{};
bool                       g_iatHooked[3]{};
std::atomic<DWORD>         g_watchdogTid{0u};
HANDLE                     g_watchdogThread = nullptr;
HANDLE                     g_watchdogStopEvent = nullptr;
bool                       g_watchdogWaitInProgress = false;

BOOL CALLBACK ReadyInitOnceCallback(PINIT_ONCE, PVOID param, PVOID*) noexcept {
    RestoreIatHooks();
    const ReadyCallback cb = g_onReady.load(std::memory_order_acquire);
    if (cb != nullptr) {
        cb(static_cast<const char*>(param));
    }
    g_readyFired.store(true, std::memory_order_release);
    return TRUE;
}

void FireReady(const char* triggerSource) noexcept {
    InitOnceExecuteOnce(&g_readyOnce, &ReadyInitOnceCallback, const_cast<char*>(triggerSource), nullptr);
}

int TryArmIatHooks(bool logDiagnostics) noexcept {
    if (g_readyFired.load(std::memory_order_acquire) ||
        g_iatClosed.load(std::memory_order_acquire)) {
        return 0;
    }

    int newlyArmed = 0;
    int totalArmed = 0;
    {
        ru::SrwExclusiveLock lock(g_iatLock);
        if (g_readyFired.load(std::memory_order_acquire) ||
            g_iatClosed.load(std::memory_order_acquire)) {
            return 0;
        }
        for (size_t i = 0u; i < std::size(kIatHooks); ++i) {
            if (!g_iatHooked[i]) {
                HMODULE mod = GetModuleHandleW(kIatHooks[i].moduleName);
                if (mod != nullptr && mem::IsMemoryReadable(kIatHooks[i].slotAddr, sizeof(void*))) {
                    void* cur = *reinterpret_cast<void* const*>(kIatHooks[i].slotAddr);
                    if (mem::IsPointerInsideModule(mod, cur)) {
                        g_iatOrig[i].store(cur, std::memory_order_release);
                        void* orig = nullptr;
                        if (mem::PatchVtableSlot(kIatHooks[i].slotAddr, kIatHooks[i].detour, &orig)) {
                            if (orig != nullptr) {
                                g_iatOrig[i].store(orig, std::memory_order_release);
                            }
                            g_iatHooked[i] = true;
                            ++newlyArmed;
                        } else {
                            g_iatOrig[i].store(nullptr, std::memory_order_release);
                        }
                    }
                }
            }
            if (g_iatHooked[i]) {
                ++totalArmed;
            }
        }
        g_armedIatCount.store(totalArmed, std::memory_order_release);
    }

    const char* tag = g_logTag.load(std::memory_order_acquire);
    if (logDiagnostics) {
        log::Debug("%s: armed %d early IAT hook(s).", tag, totalArmed);
    } else if (newlyArmed > 0) {
        log::Debug("%s: armed %d deferred IAT hook(s) (total=%d).", tag, newlyArmed, totalArmed);
    }
    return totalArmed;
}

void __cdecl Hooked_InitTerm(void* pfbegin, void* pfend) {
    const auto orig = reinterpret_cast<FnInitTerm>(g_iatOrig[0].load(std::memory_order_acquire));
    if (orig != nullptr) {
        orig(pfbegin, pfend);
    }
    // Only fire after C++ static initializers (__xc_a..__xc_z in .rdata) finish running.
    const auto beginAddr = reinterpret_cast<uintptr_t>(pfbegin);
    if (!g_readyFired.load(std::memory_order_acquire) &&
        mem::IsRangeWithin(beginAddr, sizeof(void*), kRdataStart, kRdataEnd) &&
        mem::IsExecutableUnpacked()) {
        FireReady("MSVCR110!_initterm");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_readyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireReady("MSVCR110!__getmainargs");
    }
    const auto orig = reinterpret_cast<FnGetMainArgs>(g_iatOrig[1].load(std::memory_order_acquire));
    return orig != nullptr ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const auto orig = reinterpret_cast<FnGetCommandLineA>(g_iatOrig[2].load(std::memory_order_acquire));
    LPSTR cmd = orig != nullptr ? orig() : nullptr;
    if (!g_readyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireReady("KERNEL32!GetCommandLineA");
    }
    return cmd;
}

void WatchdogLoop(HANDLE stopEvent, const char* fallbackSource) noexcept {
    ULONGLONG unpackDetectedTick = 0ULL;
    for (int attempt = 0; attempt < 12000; ++attempt) {
        if (g_readyFired.load(std::memory_order_acquire) ||
            g_iatClosed.load(std::memory_order_acquire)) {
            return;
        }
        if (stopEvent != nullptr) {
            if (WaitForSingleObject(stopEvent, 5) != WAIT_TIMEOUT) {
                return;
            }
        } else {
            Sleep(5);
        }
        if (g_readyFired.load(std::memory_order_acquire) ||
            g_iatClosed.load(std::memory_order_acquire)) {
            return;
        }
        if (g_armedIatCount.load(std::memory_order_acquire) < 3) {
            TryArmIatHooks(false);
        }
        if (mem::IsExecutableUnpacked()) {
            const ULONGLONG now = GetTickCount64();
            if (unpackDetectedTick == 0ULL) {
                unpackDetectedTick = now;
            }
            const bool hasIatHooks = g_armedIatCount.load(std::memory_order_acquire) > 0;
            const ULONGLONG graceMs = hasIatHooks ? 15000ULL : 500ULL;
            if ((now - unpackDetectedTick) >= graceMs) {
                FireReady(fallbackSource);
                return;
            }
        }
    }
    if (!g_readyFired.load(std::memory_order_acquire)) {
        log::Warn("%s: deferred unpack watchdog timed out waiting for NFS14.exe .text unpack.",
                  g_logTag.load(std::memory_order_acquire));
    }
}

DWORD WINAPI WatchdogThreadProc(LPVOID) {
    g_watchdogTid.store(GetCurrentThreadId(), std::memory_order_release);
    HANDLE stopEvent = nullptr;
    {
        ru::SrwSharedLock lock(g_watchdogLock);
        stopEvent = g_watchdogStopEvent;
    }
    WatchdogLoop(stopEvent, "DeferredUnpackWatchdog");
    return 0;
}

} // namespace

void RestoreIatHooks() noexcept {
    ru::SrwExclusiveLock lock(g_iatLock);
    g_iatClosed.store(true, std::memory_order_release);
    for (size_t i = 0u; i < std::size(kIatHooks); ++i) {
        if (g_iatHooked[i]) {
            if (void* orig = g_iatOrig[i].load(std::memory_order_acquire)) {
                mem::PatchVtableSlot(kIatHooks[i].slotAddr, orig, nullptr);
            }
            g_iatHooked[i] = false;
        }
    }
    g_armedIatCount.store(0, std::memory_order_release);
}

void Stop(bool waitForWatchdog) noexcept {
    RestoreIatHooks();

    HANDLE hThread = nullptr;
    HANDLE hEventToSignal = nullptr;
    HANDLE hEventToClose = nullptr;
    bool shouldWait = false;
    {
        ru::SrwExclusiveLock lock(g_watchdogLock);
        hEventToSignal = g_watchdogStopEvent;
        if (waitForWatchdog &&
            g_watchdogThread != nullptr &&
            !g_watchdogWaitInProgress) {
            if (g_watchdogTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
                hThread = g_watchdogThread;
                g_watchdogThread = nullptr;
                g_watchdogWaitInProgress = true;
                shouldWait = true;
            } else {
                // Self-thread Stop() invoked from FireReady inside the watchdog: close the
                // thread handle now; g_watchdogStopEvent is released when the final Stop() runs.
                CloseHandle(g_watchdogThread);
                g_watchdogThread = nullptr;
            }
        } else if (!shouldWait && g_watchdogThread == nullptr && !g_watchdogWaitInProgress) {
            hEventToClose = g_watchdogStopEvent;
            g_watchdogStopEvent = nullptr;
        }
    }

    if (hEventToSignal != nullptr) {
        SetEvent(hEventToSignal);
    }
    if (shouldWait && hThread != nullptr) {
        WaitForSingleObject(hThread, 5000);
        CloseHandle(hThread);
        HANDLE eventCleanup = nullptr;
        {
            ru::SrwExclusiveLock lock(g_watchdogLock);
            eventCleanup = g_watchdogStopEvent;
            g_watchdogStopEvent = nullptr;
            g_watchdogWaitInProgress = false;
        }
        if (eventCleanup != nullptr) {
            CloseHandle(eventCleanup);
        }
    } else if (hEventToClose != nullptr) {
        CloseHandle(hEventToClose);
    }
}

void Start(ReadyCallback onReady, const char* logTag, bool spawnWatchdogThread) noexcept {
    if (logTag != nullptr && logTag[0] != '\0') {
        g_logTag.store(logTag, std::memory_order_release);
    }
    g_onReady.store(onReady, std::memory_order_release);
    TryArmIatHooks(true);

    if (!spawnWatchdogThread) {
        return;
    }

    ru::SrwExclusiveLock lock(g_watchdogLock);
    if (!g_readyFired.load(std::memory_order_acquire) &&
        !g_iatClosed.load(std::memory_order_acquire) &&
        g_watchdogThread == nullptr) {
        if (g_watchdogStopEvent == nullptr) {
            g_watchdogStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        if (g_watchdogStopEvent != nullptr) {
            g_watchdogThread = CreateThread(nullptr, 0, &WatchdogThreadProc, nullptr, 0, nullptr);
            if (g_watchdogThread == nullptr) {
                CloseHandle(g_watchdogStopEvent);
                g_watchdogStopEvent = nullptr;
            }
        }
    }
}

void RunBlocking(ReadyCallback onReady, const char* logTag) noexcept {
    Start(onReady, logTag, false);
    WatchdogLoop(nullptr, "Watchdog");
}

} // namespace ru::unpack
