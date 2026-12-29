// SPDX-License-Identifier: MIT
#include "display/window/WindowModeController.h"
#include "display/window/DisplayHub.h"
#include "display/window/AntiLag2.h"
#include "display/window/NvidiaReflex.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineAddresses.h"
#include "frostbite/Singletons.h"

#include <windows.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ru::display {
namespace {

// ---------------------------------------------------------------------------
// 1. High-DPI Awareness Fix (1440p / 4K scaling > 100%)
// ---------------------------------------------------------------------------

std::atomic<bool> g_dpiFixApplied{false};

void ApplyDpiFixInternal(bool allowLoadLibrary) {
    if (g_dpiFixApplied.load(std::memory_order_acquire)) {
        return;
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32 && allowLoadLibrary) {
        user32 = LoadLibraryW(L"user32.dll");
    }

    if (user32) {
        using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        auto setContext = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (setContext) {
            constexpr auto kPerMonitorAwareV2 = static_cast<intptr_t>(-4);
            if (setContext(reinterpret_cast<DPI_AWARENESS_CONTEXT>(kPerMonitorAwareV2))) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Debug("DisplayHub: SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2) succeeded.");
                return;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Debug("DisplayHub: Process DPI awareness already set (ERROR_ACCESS_DENIED).");
                return;
            }
        }
    }

    HMODULE shcore = GetModuleHandleW(L"shcore.dll");
    if (!shcore && allowLoadLibrary) {
        shcore = LoadLibraryW(L"shcore.dll");
    }
    if (shcore) {
        using SetProcessDpiAwarenessFn = HRESULT(WINAPI*)(int);
        auto setAwareness = reinterpret_cast<SetProcessDpiAwarenessFn>(
            GetProcAddress(shcore, "SetProcessDpiAwareness"));
        if (setAwareness) {
            constexpr int kProcessPerMonitorDpiAware = 2;
            const HRESULT hr = setAwareness(kProcessPerMonitorDpiAware);
            if (SUCCEEDED(hr) || hr == E_ACCESSDENIED) {
                g_dpiFixApplied.store(true, std::memory_order_release);
                ru::log::Debug("DisplayHub: Shcore!SetProcessDpiAwareness(PER_MONITOR) succeeded (hr=0x%08lX).",
                              static_cast<unsigned long>(hr));
                return;
            }
        }
    }

    if (user32) {
        using SetProcessDPIAwareFn = BOOL(WINAPI*)();
        auto setAware = reinterpret_cast<SetProcessDPIAwareFn>(
            GetProcAddress(user32, "SetProcessDPIAware"));
        if (setAware && setAware()) {
            g_dpiFixApplied.store(true, std::memory_order_release);
            ru::log::Debug("DisplayHub: user32!SetProcessDPIAware() fallback succeeded.");
            return;
        }
    }
}


constexpr uintptr_t kPrimaryWindowHwndGlobalPtr = ru::frostbite::kGlobalPrimaryWindowHwnd;
constexpr uintptr_t kClassInfoDxDisplaySettings = 0x141F8A060ULL;
constexpr uintptr_t kAddrApplyWindowedMove      = 0x14098E650ULL;
constexpr uintptr_t kAddrApplyWindowedMoveEnd   = 0x14098E702ULL;

std::atomic<bool>      g_installed{false};
std::atomic<uintptr_t> g_cachedSwapChainHwnd{0};
std::atomic<bool>      g_isSwapChainExclusive{false};
std::atomic<bool>      g_triedLoadShcore{false};

ru::NoDestruct<SafetyHookInline> g_applyWindowedMoveHook{};
bool                             g_windowedMoveHooked = false;

SRWLOCK g_wndProcLock       = SRWLOCK_INIT;
HWND    g_subclassedHwnd    = nullptr;
WNDPROC g_origGameWndProc   = nullptr;
bool    g_subclassedUnicode = false;

std::atomic<bool>      g_initialBootFocusDone{false};
std::atomic<bool>      g_pendingInitialBootFocus{false};
std::atomic<bool>      g_pendingFullscreenMinimize{false};
std::atomic<bool>      g_pendingFullscreenTaskbarStyle{false};
std::atomic<uint32_t>  g_initialBootFocusAttempts{0};
std::atomic<ULONGLONG> g_initialBootFocusStartTick{0};
std::atomic<ULONGLONG> g_nextInitialBootFocusTick{0};

void ClaimInitialBootFocusOnOwnerThread(HWND hwnd) noexcept {
    if (g_initialBootFocusDone.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    if (IsIconic(hwnd)) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    if (GetForegroundWindow() == hwnd) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    const uint32_t attempt = g_initialBootFocusAttempts.fetch_add(1u, std::memory_order_acq_rel) + 1u;

    ShowWindow(hwnd, SW_SHOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);

    bool usedThreadAttach = false;
    if (GetForegroundWindow() != hwnd) {
        const HWND fgHwnd = GetForegroundWindow();
        const DWORD curTid = GetCurrentThreadId();
        const DWORD fgTid = fgHwnd ? GetWindowThreadProcessId(fgHwnd, nullptr) : 0u;
        if (fgHwnd != nullptr && fgTid != 0u && fgTid != curTid && !IsHungAppWindow(fgHwnd)) {
            const bool attached = (AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
            usedThreadAttach = attached;
            BringWindowToTop(hwnd);
            SetForegroundWindow(hwnd);
            SetActiveWindow(hwnd);
            SetFocus(hwnd);
            if (attached) {
                AttachThreadInput(curTid, fgTid, FALSE);
            }
        }
    }

    if (GetForegroundWindow() != hwnd) {
        // Brief z-order nudge for DWM/launcher overlay races, immediately restoring non-topmost state.
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        SetActiveWindow(hwnd);
        SetFocus(hwnd);
    }

    if (GetForegroundWindow() == hwnd) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        ru::log::Debug(
            "DisplayHub: Claimed initial foreground focus on boot (HWND=0x%p, attempt=%u, attach=%d).",
            static_cast<void*>(hwnd),
            attempt,
            usedThreadAttach ? 1 : 0);
        return;
    }

    constexpr uint32_t kMaxBootFocusAttempts = 3u;
    if (attempt >= kMaxBootFocusAttempts) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        ru::log::Debug(
            "DisplayHub: Deferred initial focus after %u attempt(s); respecting current foreground window.",
            attempt);
    } else {
        g_nextInitialBootFocusTick.store(GetTickCount64() + 450ULL, std::memory_order_release);
    }
}

void RequestInitialBootFocusIfNeededImpl(HWND hwnd) noexcept {
    if (g_initialBootFocusDone.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    if (GetForegroundWindow() == hwnd) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    const ULONGLONG now = GetTickCount64();
    ULONGLONG startTick = g_initialBootFocusStartTick.load(std::memory_order_relaxed);
    if (startTick == 0ULL) {
        if (g_initialBootFocusStartTick.compare_exchange_strong(
                startTick, now, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            startTick = now;
        }
    }

    // Only attempt during the first 3.5s after swapchain creation so later Alt+Tab is never touched.
    if (now - startTick > 3500ULL) {
        g_initialBootFocusDone.store(true, std::memory_order_release);
        return;
    }

    const ULONGLONG nextTick = g_nextInitialBootFocusTick.load(std::memory_order_acquire);
    if (now < nextTick) {
        return;
    }

    if (!g_pendingInitialBootFocus.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(hwnd, WM_NULL, 0, 0);
    }
}


bool IsWindowInCurrentProcess(HWND target) noexcept {
    if (!target) {
        return false;
    }
    DWORD pid = 0u;
    GetWindowThreadProcessId(target, &pid);
    return (pid == GetCurrentProcessId());
}

constexpr UINT kMsgApplyWindowPos = WM_APP + 0x52u;
void ApplyPendingWindowPosOnOwnerThread(HWND expectedHwnd) noexcept;

void ClearPendingAsyncWindowPosImpl() noexcept;

bool ComputeFullscreenTaskbarStyles(
    LONG_PTR curStyle,
    LONG_PTR curExStyle,
    bool forceVisible,
    LONG_PTR& outStyle,
    LONG_PTR& outExStyle) noexcept {
    LONG_PTR desiredStyle = curStyle;
    // Match ApplyBorderlessWindow's borderless popup flags: native -Window.BordersEnable 0 creates
    // a bare WS_POPUP (ex=0) without WS_SYSMENU or WS_EX_APPWINDOW, which causes Windows 10/11
    // taskbar and Alt-Tab restore to refuse focus once the fullscreen window is minimized.
    desiredStyle &= ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX);
    desiredStyle |= static_cast<LONG_PTR>(WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX);
    if (forceVisible) {
        desiredStyle |= static_cast<LONG_PTR>(WS_VISIBLE);
    }

    LONG_PTR desiredExStyle = curExStyle;
    desiredExStyle &= ~static_cast<LONG_PTR>(
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE |
        WS_EX_TOOLWINDOW);
    desiredExStyle |= static_cast<LONG_PTR>(WS_EX_APPWINDOW);

    outStyle   = desiredStyle;
    outExStyle = desiredExStyle;
    return (curStyle != desiredStyle) || (curExStyle != desiredExStyle);
}

void EnsureFullscreenTaskbarStyleOnOwnerThread(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) ||
        g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        return;
    }
    const LONG_PTR curStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredStyle     = 0;
    LONG_PTR desiredExStyle   = 0;
    if (!ComputeFullscreenTaskbarStyles(curStyle, curExStyle, false, desiredStyle, desiredExStyle)) {
        return;
    }
    if (curStyle != desiredStyle) {
        SetWindowLongPtrW(hwnd, GWL_STYLE, desiredStyle);
    }
    if (curExStyle != desiredExStyle) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredExStyle);
    }
    SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void RequestFullscreenTaskbarStyleOnOwnerThreadImpl(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }
    g_pendingFullscreenTaskbarStyle.store(true, std::memory_order_release);
    PostMessageW(hwnd, WM_NULL, 0, 0);
}

LRESULT CALLBACK Hooked_GameWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto getOrigProc = [&](bool& outUnicode) noexcept -> WNDPROC {
        AcquireSRWLockShared(&g_wndProcLock);
        WNDPROC proc = (g_subclassedHwnd == hwnd) ? g_origGameWndProc : nullptr;
        outUnicode   = (g_subclassedHwnd == hwnd) ? g_subclassedUnicode : (IsWindowUnicode(hwnd) != FALSE);
        ReleaseSRWLockShared(&g_wndProcLock);
        return proc;
    };

    auto callOrigOrDef = [&](UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
        bool isUnicode = false;
        WNDPROC origProc = getOrigProc(isUnicode);
        if (origProc) {
            return isUnicode ? CallWindowProcW(origProc, hwnd, m, wp, lp)
                             : CallWindowProcA(origProc, hwnd, m, wp, lp);
        }
        return isUnicode ? DefWindowProcW(hwnd, m, wp, lp)
                         : DefWindowProcA(hwnd, m, wp, lp);
    };

    if (HandleNvidiaReflexWindowMessage(msg)) {
        return 0;
    }

    if (msg != WM_NCDESTROY) {
        const ru::events::WndProcResult obs = ru::events::DispatchWndProcObservers(
            hwnd, static_cast<uint32_t>(msg), static_cast<uintptr_t>(wParam), static_cast<intptr_t>(lParam));
        if (obs.handled) {
            return static_cast<LRESULT>(obs.lresult);
        }
    }

    if (g_pendingInitialBootFocus.exchange(false, std::memory_order_acq_rel)) {
        ClaimInitialBootFocusOnOwnerThread(hwnd);
    }

    if (g_pendingFullscreenTaskbarStyle.exchange(false, std::memory_order_acq_rel)) {
        const Config cfg = ru::Config::Get();
        if (cfg.windowMode == WindowMode::Fullscreen &&
            g_installed.load(std::memory_order_acquire) &&
            !g_isSwapChainExclusive.load(std::memory_order_acquire)) {
            EnsureFullscreenTaskbarStyleOnOwnerThread(hwnd);
        }
    }

    if (g_pendingFullscreenMinimize.load(std::memory_order_acquire) &&
        !g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        if (g_pendingFullscreenMinimize.exchange(false, std::memory_order_acq_rel)) {
            const Config cfg = ru::Config::Get();
            if (cfg.windowMode == WindowMode::Fullscreen &&
                g_installed.load(std::memory_order_acquire) &&
                IsWindow(hwnd) &&
                !IsIconic(hwnd) &&
                !ru::state::IsGameWindowForeground()) {
                ClearPendingAsyncWindowPosImpl();
                EnsureFullscreenTaskbarStyleOnOwnerThread(hwnd);
                ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
            }
        }
    }

    // Apply any deferred style/position update posted from a non-owner thread directly on the
    // window-owning GUI thread (avoids cross-thread SetWindowLongPtrW / WM_NCDESTROY deadlocks).
    if (msg == kMsgApplyWindowPos) {
        ApplyPendingWindowPosOnOwnerThread(hwnd);
        return 0;
    }

    switch (msg) {
        case WM_ACTIVATEAPP:
            if (wParam != FALSE) {
                ru::state::SetGameWindowForeground(!IsIconic(hwnd));
                NotifyAntiLag2WindowActive(true);
                g_pendingFullscreenMinimize.store(false, std::memory_order_release);
                g_initialBootFocusDone.store(true, std::memory_order_release);
            } else {
                ru::state::SetGameWindowForeground(false);
                NotifyAntiLag2WindowActive(false);
                const Config cfg = ru::Config::Get();
                if (cfg.windowMode == WindowMode::Fullscreen &&
                    g_installed.load(std::memory_order_acquire) &&
                    !IsIconic(hwnd)) {
                    g_pendingFullscreenMinimize.store(true, std::memory_order_release);
                    if (!g_isSwapChainExclusive.load(std::memory_order_acquire)) {
                        PostMessageW(hwnd, WM_NULL, 0, 0);
                    }
                }
            }
            break;
        case WM_ACTIVATE: {
            const bool minimized = (HIWORD(wParam) != 0u);
            if (LOWORD(wParam) != WA_INACTIVE && !minimized) {
                ru::state::SetGameWindowForeground(true);
                NotifyAntiLag2WindowActive(true);
            } else if (minimized || !IsWindowInCurrentProcess(reinterpret_cast<HWND>(lParam))) {
                ru::state::SetGameWindowForeground(false);
            }
            break;
        }
        case WM_KILLFOCUS: {
            const HWND nextHwnd = reinterpret_cast<HWND>(wParam);
            if (nextHwnd != nullptr && !IsWindowInCurrentProcess(nextHwnd)) {
                ru::state::SetGameWindowForeground(false);
            }
            break;
        }
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) {
                ru::state::SetGameWindowForeground(false);
            }
            break;
        case WM_NCDESTROY: {
            ru::events::DispatchCleanExit();
            WNDPROC origProc = nullptr;
            bool isUnicode = false;
            AcquireSRWLockExclusive(&g_wndProcLock);
            if (g_subclassedHwnd == hwnd) {
                origProc            = g_origGameWndProc;
                isUnicode           = g_subclassedUnicode;
                g_subclassedHwnd    = nullptr;
                g_origGameWndProc   = nullptr;
                g_subclassedUnicode = false;
                ru::state::SetGameWindowForeground(false);
                NotifyAntiLag2WindowActive(true);
            }
            ReleaseSRWLockExclusive(&g_wndProcLock);
            if (origProc) {
                if (isUnicode) {
                    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
                    return CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
                }
                SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
                return CallWindowProcA(origProc, hwnd, msg, wParam, lParam);
            }
            return (IsWindowUnicode(hwnd) != FALSE)
                       ? DefWindowProcW(hwnd, msg, wParam, lParam)
                       : DefWindowProcA(hwnd, msg, wParam, lParam);
        }
        default:
            break;
    }

    return callOrigOrDef(msg, wParam, lParam);
}

void EnsureGameWindowSubclassedImpl(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    AcquireSRWLockShared(&g_wndProcLock);
    const bool alreadyDone = (g_subclassedHwnd == hwnd && g_origGameWndProc != nullptr);
    ReleaseSRWLockShared(&g_wndProcLock);
    if (alreadyDone) {
        return;
    }

    AcquireSRWLockExclusive(&g_wndProcLock);
    if (g_subclassedHwnd == nullptr && IsWindow(hwnd)) {
        NotifyAntiLag2WindowActive(true);
        const bool isUnicode = (IsWindowUnicode(hwnd) != FALSE);
        const LONG_PTR prev = isUnicode
                                  ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc))
                                  : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc));
        if (prev != 0 && prev != reinterpret_cast<LONG_PTR>(&Hooked_GameWndProc)) {
            g_subclassedHwnd    = hwnd;
            g_origGameWndProc   = reinterpret_cast<WNDPROC>(prev);
            g_subclassedUnicode = isUnicode;
            ru::state::SetGameWindowHwnd(hwnd);
            const HWND fg = GetForegroundWindow();
            ru::state::SetGameWindowForeground(
                !IsIconic(hwnd) && (fg == hwnd || IsWindowInCurrentProcess(fg)));
            ru::log::Debug(
                "DisplayHub: Subclassed game HWND 0x%p WndProc (%s) for Photo Mode raw mouse input.",
                static_cast<void*>(hwnd),
                isUnicode ? "Unicode" : "ANSI");
        }
    }
    ReleaseSRWLockExclusive(&g_wndProcLock);
}

HWND ReadPrimaryGameHwndSeh() noexcept {
    if (ru::mem::IsMainExecutableRivalsX64()) {
        __try {
            const HWND primary = *reinterpret_cast<HWND const*>(kPrimaryWindowHwndGlobalPtr);
            if (primary != nullptr && IsWindow(primary)) {
                return primary;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return nullptr;
}

HWND ResolveGameWindowHwndImpl() noexcept {
    const HWND cached = reinterpret_cast<HWND>(g_cachedSwapChainHwnd.load(std::memory_order_relaxed));
    if (cached != nullptr && IsWindow(cached)) {
        return cached;
    }
    return ReadPrimaryGameHwndSeh();
}

bool TryReadGstRenderResolutionSehImpl(uint32_t& outWidth, uint32_t& outHeight) noexcept {
    outWidth  = 0;
    outHeight = 0;
    float w = 0.0f;
    float h = 0.0f;
    if (ru::frostbite::QueryProfileOptionFloatSeh(
            ru::frostbite::kOffProfileOptionsGstRender, "ResolutionWidth", 0.0f, w) &&
        ru::frostbite::QueryProfileOptionFloatSeh(
            ru::frostbite::kOffProfileOptionsGstRender, "ResolutionHeight", 0.0f, h) &&
        std::isfinite(w) && std::isfinite(h) && w >= 320.0f && h >= 200.0f && w <= 16384.0f && h <= 16384.0f) {
        outWidth  = static_cast<uint32_t>(std::lround(w));
        outHeight = static_cast<uint32_t>(std::lround(h));
        return true;
    }
    return false;
}

bool SyncDxDisplaySettingsResolutionSehImpl(uint32_t& ioWidth, uint32_t& ioHeight, bool writeTarget) noexcept {
    if (!ru::mem::IsMainExecutableRivalsX64()) {
        return false;
    }
    const uintptr_t addr = ru::frostbite::QuerySettingsContainerSafe(kClassInfoDxDisplaySettings);
    if (addr == 0u) {
        return false;
    }

    // Verified DxDisplaySettings offsets (#209): +0x28 FullscreenHeight, +0x2C FullscreenWidth, +0x72 VSyncEnable.
    if (writeTarget && ioWidth >= 320u && ioHeight >= 200u) {
        const bool okRes = ru::seh::WriteFieldSafeNoProtect<uint32_t>(addr + 0x2CULL, ioWidth) &&
                           ru::seh::WriteFieldSafeNoProtect<uint32_t>(addr + 0x28ULL, ioHeight);
        (void)ru::seh::WriteFieldSafeNoProtect<uint8_t>(addr + 0x72ULL, ru::Config::Get().vsync ? 1u : 0u);
        return okRes;
    }
    uint32_t fsHeight = 0;
    uint32_t fsWidth  = 0;
    if (ru::seh::SafeReadU32(addr + 0x28ULL, fsHeight) &&
        ru::seh::SafeReadU32(addr + 0x2CULL, fsWidth) &&
        fsWidth >= 320u && fsHeight >= 200u && fsWidth <= 16384u && fsHeight <= 16384u) {
        ioWidth  = fsWidth;
        ioHeight = fsHeight;
        return true;
    }
    return false;
}

struct AsyncWindowPosParams {
    HWND hwnd;
    HWND insertAfter;
    LONG_PTR desiredStyle;
    LONG_PTR desiredExStyle;
    int x;
    int y;
    int w;
    int h;
    UINT swpFlags;
    bool skipIfExclusive;
};

SRWLOCK g_windowPosLock = SRWLOCK_INIT;
AsyncWindowPosParams g_pendingWindowPos{};
bool g_hasPendingWindowPos = false;

std::atomic<bool> g_shuttingDownWindowWorker{false};

void ClearPendingAsyncWindowPosImpl() noexcept {
    AcquireSRWLockExclusive(&g_windowPosLock);
    g_hasPendingWindowPos = false;
    ReleaseSRWLockExclusive(&g_windowPosLock);
}


void ApplyPendingWindowPosOnOwnerThread(HWND expectedHwnd) noexcept {
    AsyncWindowPosParams p{};
    AcquireSRWLockExclusive(&g_windowPosLock);
    if (!g_hasPendingWindowPos || g_shuttingDownWindowWorker.load(std::memory_order_acquire)) {
        g_hasPendingWindowPos = false;
        ReleaseSRWLockExclusive(&g_windowPosLock);
        return;
    }
    p = g_pendingWindowPos;
    g_hasPendingWindowPos = false;
    ReleaseSRWLockExclusive(&g_windowPosLock);

    if (p.skipIfExclusive && g_isSwapChainExclusive.load(std::memory_order_acquire)) {
        return;
    }
    if (p.hwnd == nullptr || p.hwnd != expectedHwnd || !IsWindow(p.hwnd) || IsIconic(p.hwnd)) {
        return;
    }

    const LONG_PTR curStyle = GetWindowLongPtrW(p.hwnd, GWL_STYLE);
    if (curStyle != p.desiredStyle) {
        SetWindowLongPtrW(p.hwnd, GWL_STYLE, p.desiredStyle);
    }

    const LONG_PTR curExStyle = GetWindowLongPtrW(p.hwnd, GWL_EXSTYLE);
    if (curExStyle != p.desiredExStyle) {
        SetWindowLongPtrW(p.hwnd, GWL_EXSTYLE, p.desiredExStyle);
    }

    SetWindowPos(
        p.hwnd,
        p.insertAfter,
        p.x,
        p.y,
        p.w,
        p.h,
        p.swpFlags);
}

void DispatchWindowStyleAndPos(
    HWND hwnd,
    HWND insertAfter,
    LONG_PTR desiredStyle,
    LONG_PTR desiredExStyle,
    int x,
    int y,
    int w,
    int h,
    UINT swpFlags,
    bool skipIfExclusive = false) {
    const LONG_PTR curStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    const DWORD ownerTid = GetWindowThreadProcessId(hwnd, nullptr);
    if (ownerTid == GetCurrentThreadId()) {
        ClearPendingAsyncWindowPosImpl();

        if (skipIfExclusive && g_isSwapChainExclusive.load(std::memory_order_acquire)) {
            return;
        }
        if (curStyle != desiredStyle) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, desiredStyle);
        }
        if (curExStyle != desiredExStyle) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredExStyle);
        }
        SetWindowPos(hwnd, insertAfter, x, y, w, h, swpFlags);
    } else {
        // Never call synchronous cross-thread SetWindowLongPtrW / SetWindowPos from a DXGI
        // render thread or a worker thread (which can deadlock with WM_NCDESTROY on the GUI
        // thread). Store latest-wins parameters in the mailbox and post a message to the
        // subclassed window so Hooked_GameWndProc applies them on the owning GUI thread.
        bool shouldPost = false;
        bool isSubclassed = false;
        {
            AcquireSRWLockShared(&g_wndProcLock);
            isSubclassed = (g_subclassedHwnd == hwnd && g_origGameWndProc != nullptr);
            ReleaseSRWLockShared(&g_wndProcLock);
        }
        AcquireSRWLockExclusive(&g_windowPosLock);
        if (!g_shuttingDownWindowWorker.load(std::memory_order_acquire) && isSubclassed) {
            g_pendingWindowPos = AsyncWindowPosParams{
                hwnd,
                insertAfter,
                desiredStyle,
                desiredExStyle,
                x,
                y,
                w,
                h,
                swpFlags,
                skipIfExclusive,
            };
            g_hasPendingWindowPos = true;
            shouldPost = true;
        }
        ReleaseSRWLockExclusive(&g_windowPosLock);

        if (shouldPost) {
            if (!PostMessageW(hwnd, kMsgApplyWindowPos, 0, 0)) {
                ClearPendingAsyncWindowPosImpl();
            }
        } else if (!g_shuttingDownWindowWorker.load(std::memory_order_acquire)) {
            SetWindowPos(hwnd, insertAfter, x, y, w, h, swpFlags | SWP_ASYNCWINDOWPOS);
        }
    }
}

void GetMonitorBoundsForWindowImpl(HWND hwnd, IDXGIOutput* pTarget, RECT& outMonRect, RECT& outWorkRect) noexcept {
    bool haveRect = false;

    if (pTarget) {
        DXGI_OUTPUT_DESC outDesc{};
        if (SUCCEEDED(pTarget->GetDesc(&outDesc))) {
            outMonRect  = outDesc.DesktopCoordinates;
            outWorkRect = outDesc.DesktopCoordinates;
            haveRect    = true;
        }
    }

    HMONITOR hMon = (hwnd && IsWindow(hwnd))
                        ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        if (!haveRect) {
            outMonRect = mi.rcMonitor;
            haveRect   = true;
        }
        outWorkRect = mi.rcWork;
    } else if (!haveRect) {
        outMonRect  = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        outWorkRect = outMonRect;
    }
}

void ApplyBorderlessWindowImpl(
    HWND hwnd,
    int width,
    int height,
    IDXGIOutput* pTarget,
    bool forceApply = false,
    bool allowActivate = false) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }

    RECT monRect{};
    RECT workRect{};
    GetMonitorBoundsForWindowImpl(hwnd, pTarget, monRect, workRect);

    const int monW = monRect.right - monRect.left;
    const int monH = monRect.bottom - monRect.top;

    // Cover the full target monitor cleanly (1:1 at native 1440p/4K, scaled cleanly otherwise).
    const int targetW = (monW > 0) ? monW : width;
    const int targetH = (monH > 0) ? monH : height;

    const LONG_PTR curStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR desiredStyle = curStyle;
    // Strip frame/border bits while ensuring WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX so Windows 10/11
    // Alt-Tab and taskbar restore work cleanly (native -Window.BordersEnable 0 omits WS_SYSMENU and
    // WS_EX_APPWINDOW) with zero non-client border pixels (DirectFlip / Independent Flip preserved).
    desiredStyle &= ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX);
    desiredStyle |= static_cast<LONG_PTR>(WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX);

    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredExStyle = curExStyle;
    desiredExStyle &= ~static_cast<LONG_PTR>(
        WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE |
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
    desiredExStyle |= static_cast<LONG_PTR>(WS_EX_APPWINDOW);

    RECT curRect{};
    const bool haveCurRect = (GetWindowRect(hwnd, &curRect) != FALSE);
    if (!forceApply &&
        haveCurRect &&
        curStyle == desiredStyle &&
        curExStyle == desiredExStyle &&
        curRect.left == monRect.left &&
        curRect.top == monRect.top &&
        (curRect.right - curRect.left) == targetW &&
        (curRect.bottom - curRect.top) == targetH) {
        return;
    }

    const bool needClearTopmost = (curExStyle & static_cast<LONG_PTR>(WS_EX_TOPMOST)) != 0;
    const UINT swpFlags = (allowActivate ? 0u : static_cast<UINT>(SWP_NOACTIVATE)) |
                          ((allowActivate || needClearTopmost) ? 0u : static_cast<UINT>(SWP_NOZORDER)) |
                          SWP_FRAMECHANGED | SWP_SHOWWINDOW;
    DispatchWindowStyleAndPos(
        hwnd,
        HWND_NOTOPMOST,
        desiredStyle,
        desiredExStyle,
        monRect.left,
        monRect.top,
        targetW,
        targetH,
        swpFlags);

    ru::log::Debug(
        "DisplayHub: Applied borderless window rect (%ld,%ld %dx%d, style=0x%08lX->0x%08lX, ex=0x%08lX->0x%08lX) for requested %dx%d.",
        monRect.left, monRect.top, targetW, targetH,
        static_cast<unsigned long>(curStyle), static_cast<unsigned long>(desiredStyle),
        static_cast<unsigned long>(curExStyle), static_cast<unsigned long>(desiredExStyle),
        width, height);
}

void AdjustWindowRectForTargetMonitor(HWND hwnd, RECT& rect, DWORD style, DWORD exStyle) noexcept {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    auto adjustForDpi = user32
                            ? reinterpret_cast<AdjustWindowRectExForDpiFn>(
                                  GetProcAddress(user32, "AdjustWindowRectExForDpi"))
                            : nullptr;

    if (adjustForDpi) {
        UINT dpi = 0;

        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (!shcore && !g_triedLoadShcore.exchange(true, std::memory_order_acq_rel)) {
            shcore = LoadLibraryW(L"shcore.dll");
        }
        if (shcore) {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            auto getDpiForMonitor = reinterpret_cast<GetDpiForMonitorFn>(
                GetProcAddress(shcore, "GetDpiForMonitor"));
            if (getDpiForMonitor) {
                HMONITOR hMon = (hwnd && IsWindow(hwnd))
                                    ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                                    : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
                UINT dpiX = 0;
                UINT dpiY = 0;
                constexpr int kMdtEffectiveDpi = 0;
                if (hMon && SUCCEEDED(getDpiForMonitor(hMon, kMdtEffectiveDpi, &dpiX, &dpiY)) && dpiX > 0U) {
                    dpi = dpiX;
                }
            }
        }

        if (dpi == 0U && user32 && hwnd && IsWindow(hwnd)) {
            using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
            auto getDpiForWindow = reinterpret_cast<GetDpiForWindowFn>(
                GetProcAddress(user32, "GetDpiForWindow"));
            if (getDpiForWindow) {
                const UINT winDpi = getDpiForWindow(hwnd);
                if (winDpi > 0U) {
                    dpi = winDpi;
                }
            }
        }

        if (dpi > 0U && adjustForDpi(&rect, style, FALSE, exStyle, dpi)) {
            return;
        }
    }

    AdjustWindowRectEx(&rect, style, FALSE, exStyle);
}

void ApplyWindowedModeImpl(
    HWND hwnd,
    int clientWidth,
    int clientHeight,
    bool forceApply = false,
    bool allowActivate = false) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
        return;
    }

    RECT monRect{};
    RECT workRect{};
    GetMonitorBoundsForWindowImpl(hwnd, nullptr, monRect, workRect);

    const int monW = monRect.right - monRect.left;
    const int monH = monRect.bottom - monRect.top;
    const int reqW = (clientWidth >= 320) ? clientWidth : ((monW > 0) ? monW : 1280);
    const int reqH = (clientHeight >= 200) ? clientHeight : ((monH > 0) ? monH : 720);

    const LONG_PTR curStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR desiredStyle = (curStyle & ~static_cast<LONG_PTR>(WS_POPUP)) |
                            static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW | WS_VISIBLE);

    const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR desiredExStyle = (curExStyle | static_cast<LONG_PTR>(WS_EX_WINDOWEDGE)) &
                              ~static_cast<LONG_PTR>(WS_EX_TOPMOST);

    RECT adjRect{0, 0, reqW, reqH};
    AdjustWindowRectForTargetMonitor(
        hwnd,
        adjRect,
        static_cast<DWORD>(desiredStyle),
        static_cast<DWORD>(desiredExStyle));
    const int outerW = adjRect.right - adjRect.left;
    const int outerH = adjRect.bottom - adjRect.top;

    const int workW = workRect.right - workRect.left;
    const int workH = workRect.bottom - workRect.top;
    const int posX = (workW > outerW) ? (workRect.left + (workW - outerW) / 2) : workRect.left;
    const int posY = (workH > outerH) ? (workRect.top + (workH - outerH) / 2) : workRect.top;

    RECT curClient{};
    const bool haveCurClient = (GetClientRect(hwnd, &curClient) != FALSE);
    if (!forceApply &&
        haveCurClient &&
        curStyle == desiredStyle &&
        curExStyle == desiredExStyle &&
        (curClient.right - curClient.left) == reqW &&
        (curClient.bottom - curClient.top) == reqH) {
        return;
    }

    const UINT swpFlags = (allowActivate ? 0u : static_cast<UINT>(SWP_NOACTIVATE)) |
                          SWP_FRAMECHANGED | SWP_SHOWWINDOW;
    DispatchWindowStyleAndPos(
        hwnd,
        HWND_NOTOPMOST,
        desiredStyle,
        desiredExStyle,
        posX,
        posY,
        outerW,
        outerH,
        swpFlags);

    ru::log::Info("DisplayHub: applied centered Windowed mode (%dx%d at %d,%d).",
                  reqW, reqH, posX, posY);
}

void __fastcall Hooked_ApplyWindowedMove(int width, int height) {
    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    const HWND hwnd = ResolveGameWindowHwndImpl();

    if (mode == WindowMode::Borderless) {
        // Prevent Display Apply / 15s Revert (0x14098976D -> 0x14098E650) from shrinking the
        // monitor-covering DirectFlip window to MoveWindow(0, 0, resW, resH) when FullscreenEnabled == 0.
        if (hwnd) {
            ApplyBorderlessWindowImpl(hwnd, width, height, nullptr, false);
        }
        ru::log::Debug("DisplayHub: Blocked vanilla MoveWindow(%d, %d) in Borderless mode.", width, height);
        return;
    }

    if (mode == WindowMode::Windowed && hwnd) {
        ApplyWindowedModeImpl(hwnd, width, height, true);
        return;
    }

    if (*g_applyWindowedMoveHook) {
        g_applyWindowedMoveHook->call<void>(width, height);
    }
}


} // namespace

void ApplyEarlyDpiFix() {
    // Safe to call from DllMain: never invokes LoadLibraryW.
    ApplyDpiFixInternal(false);
}

namespace window_ctrl {

void InitWindowModeController() noexcept {
    g_shuttingDownWindowWorker.store(false, std::memory_order_release);
    if (!g_dpiFixApplied.load(std::memory_order_acquire)) {
        ApplyDpiFixInternal(true);
    }

    // Hook 0x14098E650 (vanilla Display Apply / Revert MoveWindow helper) so Borderless windows
    // are never shrunk to (0, 0, resW, resH) when FullscreenEnabled == 0.
    if (!g_windowedMoveHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigApplyWindowedMove[16] = {
            0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C,
            0x24, 0x20, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
        };
        if (ru::hooks::VerifyFunctionPdata(kAddrApplyWindowedMove, kAddrApplyWindowedMoveEnd, "ApplyWindowedMove", true) &&
            ru::mem::IsMemoryReadable(kAddrApplyWindowedMove, sizeof(kSigApplyWindowedMove)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrApplyWindowedMove),
                kSigApplyWindowedMove,
                sizeof(kSigApplyWindowedMove)) == 0) {
            if (ru::hooks::InstallInlineHook(
                    g_applyWindowedMoveHook,
                    kAddrApplyWindowedMove,
                    reinterpret_cast<void*>(&Hooked_ApplyWindowedMove),
                    "DisplayHub::ApplyWindowedMove")) {
                g_windowedMoveHooked = true;
                ru::log::Debug("DisplayHub: Hooked vanilla windowed MoveWindow helper at 0x%llX.",
                              static_cast<unsigned long long>(kAddrApplyWindowedMove));
            } else {
                ru::log::Warn("DisplayHub: Failed to hook MoveWindow helper at 0x%llX.",
                              static_cast<unsigned long long>(kAddrApplyWindowedMove));
            }
        } else {
            ru::log::Warn("DisplayHub: .pdata or prologue mismatch at 0x%llX; skipping MoveWindow guard.",
                          static_cast<unsigned long long>(kAddrApplyWindowedMove));
        }
    }

}

void ShutdownWindowModeController() noexcept {
    g_shuttingDownWindowWorker.store(true, std::memory_order_release);
    ClearPendingAsyncWindowPosImpl();
}

void SetDisplayHubInstalled(bool installed) noexcept {
    g_installed.store(installed, std::memory_order_release);
}

void SetSwapChainHwnd(HWND hwnd) noexcept {
    g_cachedSwapChainHwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_release);
}

HWND GetCachedSwapChainHwnd() noexcept {
    return reinterpret_cast<HWND>(g_cachedSwapChainHwnd.load(std::memory_order_acquire));
}

void SetSwapChainExclusive(bool exclusive) noexcept {
    g_isSwapChainExclusive.store(exclusive, std::memory_order_release);
}

bool IsSwapChainExclusive() noexcept {
    return g_isSwapChainExclusive.load(std::memory_order_acquire);
}

bool IsInitialBootFocusDone() noexcept {
    return g_initialBootFocusDone.load(std::memory_order_acquire);
}

bool IsPendingFullscreenMinimize() noexcept {
    return g_pendingFullscreenMinimize.load(std::memory_order_acquire);
}

void ClearPendingFullscreenFlags() noexcept {
    g_pendingFullscreenMinimize.store(false, std::memory_order_release);
    g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
}

void ClearPendingFullscreenTaskbarStyle() noexcept {
    g_pendingFullscreenTaskbarStyle.store(false, std::memory_order_release);
}

void ClearPendingAsyncWindowPos() noexcept {
    ClearPendingAsyncWindowPosImpl();
}

void EnsureGameWindowSubclassed(HWND hwnd) noexcept {
    EnsureGameWindowSubclassedImpl(hwnd);
}

void RequestInitialBootFocusIfNeeded(HWND hwnd) noexcept {
    RequestInitialBootFocusIfNeededImpl(hwnd);
}

void RequestFullscreenTaskbarStyleOnOwnerThread(HWND hwnd) noexcept {
    RequestFullscreenTaskbarStyleOnOwnerThreadImpl(hwnd);
}

HWND ReadPrimaryGameHwndSeh() noexcept {
    return ::ru::display::ReadPrimaryGameHwndSeh();
}

HWND ResolveGameWindowHwnd() noexcept {
    return ResolveGameWindowHwndImpl();
}

bool ComputeFullscreenTaskbarStyles(
    LONG_PTR curStyle,
    LONG_PTR curExStyle,
    bool stripTopmost,
    LONG_PTR& outStyle,
    LONG_PTR& outExStyle) noexcept {
    return ::ru::display::ComputeFullscreenTaskbarStyles(
        curStyle, curExStyle, stripTopmost, outStyle, outExStyle);
}

bool TryReadGstRenderResolutionSeh(uint32_t& outWidth, uint32_t& outHeight) noexcept {
    return TryReadGstRenderResolutionSehImpl(outWidth, outHeight);
}

bool SyncDxDisplaySettingsResolutionSeh(uint32_t& ioWidth, uint32_t& ioHeight, bool writeTarget) noexcept {
    return SyncDxDisplaySettingsResolutionSehImpl(ioWidth, ioHeight, writeTarget);
}

void GetMonitorBoundsForWindow(
    HWND hwnd,
    IDXGIOutput* pTarget,
    RECT& outMonRect,
    RECT& outWorkRect) noexcept {
    GetMonitorBoundsForWindowImpl(hwnd, pTarget, outMonRect, outWorkRect);
}

void ApplyBorderlessWindow(
    HWND hwnd,
    int reqWidth,
    int reqHeight,
    IDXGIOutput* pTarget,
    bool forceApply,
    bool allowActivate) noexcept {
    ApplyBorderlessWindowImpl(hwnd, reqWidth, reqHeight, pTarget, forceApply, allowActivate);
}

void ApplyWindowedMode(
    HWND hwnd,
    int reqWidth,
    int reqHeight,
    bool forceApply,
    bool allowActivate) noexcept {
    ApplyWindowedModeImpl(hwnd, reqWidth, reqHeight, forceApply, allowActivate);
}

} // namespace window_ctrl
} // namespace ru::display
