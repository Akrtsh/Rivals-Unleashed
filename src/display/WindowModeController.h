// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <cstdint>

struct IDXGIOutput;

namespace ru::display::window_ctrl {

// Installs the DPI awareness fallback (with LoadLibraryW allowed) and hooks
// Frostbite's windowed MoveWindow helper (0x14098E650).
void InitWindowModeController() noexcept;

// Marks the window-position mailbox as shutting down and clears pending updates.
void ShutdownWindowModeController() noexcept;

// Synchronizes DisplayHub install/swapchain state read by WndProc and window positioning.
void SetDisplayHubInstalled(bool installed) noexcept;
void SetSwapChainHwnd(HWND hwnd) noexcept;
HWND GetCachedSwapChainHwnd() noexcept;
void SetSwapChainExclusive(bool exclusive) noexcept;
bool IsSwapChainExclusive() noexcept;

bool IsInitialBootFocusDone() noexcept;
bool IsPendingFullscreenMinimize() noexcept;
void ClearPendingFullscreenFlags() noexcept;
void ClearPendingFullscreenTaskbarStyle() noexcept;
void ClearPendingAsyncWindowPos() noexcept;

void EnsureGameWindowSubclassed(HWND hwnd) noexcept;
void RequestInitialBootFocusIfNeeded(HWND hwnd) noexcept;
void RequestFullscreenTaskbarStyleOnOwnerThread(HWND hwnd) noexcept;

HWND ReadPrimaryGameHwndSeh() noexcept;
HWND ResolveGameWindowHwnd() noexcept;
bool ComputeFullscreenTaskbarStyles(
    LONG_PTR curStyle,
    LONG_PTR curExStyle,
    bool stripTopmost,
    LONG_PTR& outStyle,
    LONG_PTR& outExStyle) noexcept;
bool TryReadGstRenderResolutionSeh(uint32_t& outWidth, uint32_t& outHeight) noexcept;
bool SyncDxDisplaySettingsResolutionSeh(uint32_t& ioWidth, uint32_t& ioHeight, bool writeTarget) noexcept;

void GetMonitorBoundsForWindow(
    HWND hwnd,
    IDXGIOutput* pTarget,
    RECT& outMonRect,
    RECT& outWorkRect) noexcept;

void ApplyBorderlessWindow(
    HWND hwnd,
    int reqWidth,
    int reqHeight,
    IDXGIOutput* pTarget,
    bool forceApply = false,
    bool allowActivate = false) noexcept;

void ApplyWindowedMode(
    HWND hwnd,
    int reqWidth,
    int reqHeight,
    bool forceApply = false,
    bool allowActivate = false) noexcept;

} // namespace ru::display::window_ctrl
