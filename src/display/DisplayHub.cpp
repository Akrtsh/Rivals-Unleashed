// SPDX-License-Identifier: MIT
#include "display/DisplayHub.h"
#include "display/WindowModeController.h"
#include "display/AntiLag2.h"
#include "display/FsrDx12Bridge.h"
#include "display/LowLatencyCommon.h"
#include "display/NvidiaReflex.h"

#include "core/Callbacks.h"
#include "core/Config.h"
#include "core/HangDebugger.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/RendererLayout.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"
#include "frostbite/EngineSettings.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::display {
namespace {

// ---------------------------------------------------------------------------
// 2. Live 3-Way Window Mode (Windowed / Borderless / Fullscreen) & DXGI Hooks
// ---------------------------------------------------------------------------

constexpr uintptr_t kDx11RenderDeviceGlobalPtr  = ru::frostbite::kGlobalDx11DisplayManager;


// Dx11RenderDevice::presentScreens (0x1405EC9D0..0x1405ECFA2) post-SetFullscreenState(TRUE) sites:
// Frostbite calls 0x1405F44A0 (ResizeBuffers + DefaultRenderTarget RTV rebuild) BEFORE SetFullscreenState(TRUE)
// at 0x1405ECC92 / 0x1405ECC43, then jumps past RTV rebuild on success (0x1405ECCA7 / 0x1405ECC58).
// DXGI Flip Model (DXGI_SWAP_EFFECT_FLIP_DISCARD) requires ResizeBuffers AFTER SetFullscreenState(TRUE);
// calling 0x1405F44A0 right after SetFullscreenState(TRUE) succeeds prevents permanent freeze on Alt-Tab refocus.
constexpr uintptr_t kAddrPresentScreens             = ru::frostbite::render::kAddrPresentScreensBegin;
constexpr uintptr_t kAddrPresentScreensEnd          = ru::frostbite::render::kAddrPresentScreensEnd;
constexpr uintptr_t kAddrPostEnterFsCheck           = 0x1405ECCA5ULL;
constexpr uintptr_t kAddrPostMonitorSwitchFsCheck   = 0x1405ECC56ULL;
constexpr uintptr_t kAddrRebuildDefaultRenderTarget = 0x1405F44A0ULL;
constexpr uintptr_t kAddrRebuildDefaultRenderTargetEnd = 0x1405F457FULL;
constexpr uintptr_t kAddrDxRendererDriverError      = 0x1405EC080ULL;
constexpr uintptr_t kAddrDxRendererDriverErrorEnd   = 0x1405EC51FULL;

std::atomic<bool>     g_installed{false};
ru::NoDestruct<SafetyHookInline> g_createDXGIFactoryHook{};
ru::NoDestruct<SafetyHookInline> g_createDXGIFactory1Hook{};
ru::NoDestruct<SafetyHookInline> g_createSwapChainHook{};
ru::NoDestruct<SafetyHookInline> g_presentHook{};
ru::NoDestruct<SafetyHookInline> g_setFullscreenStateHook{};
ru::NoDestruct<SafetyHookInline> g_resizeBuffersHook{};
ru::NoDestruct<SafetyHookInline> g_resizeTargetHook{};
ru::NoDestruct<SafetyHookInline> g_driverErrorHook{};
ru::NoDestruct<SafetyHookMid>    g_postEnterFsMidHook{};
ru::NoDestruct<SafetyHookMid>    g_postMonitorSwitchFsMidHook{};
bool g_postEnterFsHooked = false;
bool g_driverErrorHooked = false;

bool InstallDisplayHubInlineHook(
    void* target,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label) noexcept {
    if (!target || !detour) {
        return false;
    }
    return ru::hooks::InstallInlineHook(outHook, reinterpret_cast<uintptr_t>(target), detour, label);
}

bool CreateApiHook(
    const wchar_t* moduleName,
    const char* procName,
    void* detour,
    ru::NoDestruct<SafetyHookInline>& outHook,
    const char* label,
    bool allowLoadLibrary = false) noexcept {
    HMODULE mod = GetModuleHandleW(moduleName);
    if (!mod && allowLoadLibrary) {
        mod = LoadLibraryW(moduleName);
    }
    if (!mod) {
        return false;
    }
    const FARPROC proc = GetProcAddress(mod, procName);
    if (!proc) {
        return false;
    }
    return InstallDisplayHubInlineHook(reinterpret_cast<void*>(proc), detour, outHook, label);
}

std::atomic<bool> g_loggedPresentVsync{false};
std::atomic<ULONGLONG> g_nextWindowStyleCheckTick{0};
std::atomic<IDXGISwapChain*> g_primarySwapChain{nullptr};
std::atomic<int> g_cachedBufferWidth{0};
std::atomic<int> g_cachedBufferHeight{0};
std::atomic<bool> g_swapChainFlipModel{false};
std::atomic<bool> g_swapChainAllowTearing{false};
std::atomic<UINT> g_swapChainAddedFlags{0u};
std::atomic<bool> g_loggedTearingPresent{false};
std::atomic<bool> g_loggedTearingRetryFallback{false};
std::atomic<bool> g_loggedDeviceRemoved{false};
std::atomic<bool> g_probedFsrCapabilities{false};
std::atomic<uint32_t> g_desiredWindowedWidth{0};
std::atomic<uint32_t> g_desiredWindowedHeight{0};
std::atomic<bool> g_pendingWindowApplyAfterFsExit{false};
std::atomic<uint32_t> g_fsExitGuardFrames{0};

SRWLOCK g_dxgiHookLock = SRWLOCK_INIT;
struct ScopedDxgiHookLock {
    ScopedDxgiHookLock() noexcept { AcquireSRWLockExclusive(&g_dxgiHookLock); }
    ~ScopedDxgiHookLock() noexcept { ReleaseSRWLockExclusive(&g_dxgiHookLock); }
    ScopedDxgiHookLock(const ScopedDxgiHookLock&) = delete;
    ScopedDxgiHookLock& operator=(const ScopedDxgiHookLock&) = delete;
};
bool g_factoryVtableHooked = false;
bool g_swapChainVtableHooked = false;



using RebuildDefaultRenderTargetFn = void(__fastcall*)(void* dx11RenderDevice, void* dx11Screen);

void OnPostEnterFullscreenMid(SafetyHookContext& ctx) noexcept {
    // eax holds HRESULT returned by SetFullscreenState(TRUE); rbx = Dx11RenderDevice*, rdi = Dx11Screen*.
    // Frostbite sets Dx11Screen+0x14 (m_isFullscreen) strictly on hr == S_OK, not SUCCEEDED(hr);
    // positive codes like DXGI_STATUS_MODE_CHANGE_IN_PROGRESS or DXGI_STATUS_OCCLUDED mean not exclusive yet.
    if (static_cast<int32_t>(ctx.rax & 0xFFFFFFFFULL) != S_OK) {
        return;
    }
    if (!g_swapChainFlipModel.load(std::memory_order_acquire)) {
        return;
    }
    if (!ctx.rbx || !ctx.rdi) {
        return;
    }
    uint8_t isFs = 0u;
    if (!ru::seh::SafeReadU8(ctx.rdi + 0x14ULL, isFs) || isFs == 0u) {
        return;
    }
    ru::log::Flush();
    auto rebuildRt = reinterpret_cast<RebuildDefaultRenderTargetFn>(kAddrRebuildDefaultRenderTarget);
    rebuildRt(reinterpret_cast<void*>(ctx.rbx), reinterpret_cast<void*>(ctx.rdi));
    ru::log::Debug("DisplayHub: Executed post-SetFullscreenState(TRUE) ResizeBuffers + RTV rebuild for Flip Model.");
}


void ReadOptionalCStringSeh(const char* ptr, char* outBuf, size_t outCap) noexcept {
    if (outBuf == nullptr || outCap == 0u) {
        return;
    }
    outBuf[0] = '\0';
    if (!ru::seh::IsPlausibleUserPtr(reinterpret_cast<uintptr_t>(ptr))) {
        return;
    }
    __try {
        size_t i = 0u;
        for (; i + 1u < outCap; ++i) {
            const char ch = ptr[i];
            if (ch == '\0') {
                break;
            }
            outBuf[i] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
        }
        outBuf[i] = '\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
    }
}

void __fastcall Hooked_DxRendererDriverError(
    void* self, uint64_t hrRaw, const char* funcName, const char* extraMsg) {
    const HRESULT hr = static_cast<HRESULT>(hrRaw);
    char funcBuf[128]{};
    char extraBuf[256]{};
    ReadOptionalCStringSeh(funcName, funcBuf, sizeof(funcBuf));
    ReadOptionalCStringSeh(extraMsg, extraBuf, sizeof(extraBuf));
    ru::log::Error(
        "DisplayHub: DxRenderer::driverError(hr=0x%08lX, func='%s', extra='%s').",
        static_cast<unsigned long>(hr),
        funcBuf[0] != '\0' ? funcBuf : "<none>",
        extraBuf[0] != '\0' ? extraBuf : "<none>");
    LogFsrDx12DeviceRemovedDiagnostics("DxRenderer::driverError", static_cast<long>(hr));
    ru::log::Flush();
    if (*g_driverErrorHook) {
        g_driverErrorHook->call<void>(self, hrRaw, funcName, extraMsg);
    }
}

struct ScopedLowLatencySwapChainTransition {
    explicit ScopedLowLatencySwapChainTransition(IUnknown* pSwapChain) noexcept {
        BeginLowLatencySwapChainTransition(pSwapChain);
    }
    ~ScopedLowLatencySwapChainTransition() noexcept {
        EndLowLatencySwapChainTransition();
    }
    ScopedLowLatencySwapChainTransition(const ScopedLowLatencySwapChainTransition&) = delete;
    ScopedLowLatencySwapChainTransition& operator=(const ScopedLowLatencySwapChainTransition&) = delete;
};

HRESULT STDMETHODCALLTYPE Hooked_SetFullscreenState(
    IDXGISwapChain* pSwapChain,
    BOOL Fullscreen,
    IDXGIOutput* pTarget) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_setFullscreenStateHook)
                   ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, Fullscreen, pTarget)
                   : E_FAIL;
    }

    ScopedLowLatencySwapChainTransition lowLatencyGuard(pSwapChain);

    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    if (mode == WindowMode::Fullscreen) {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd)) && sd.OutputWindow) {
            window_ctrl::SetSwapChainHwnd(sd.OutputWindow);
            g_cachedBufferWidth.store(static_cast<int>(sd.BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(sd.BufferDesc.Height), std::memory_order_relaxed);
        }
        ru::log::Flush();
        const HRESULT hr = (*g_setFullscreenStateHook)
                               ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, Fullscreen, pTarget)
                               : E_FAIL;
        // Match Frostbite's Dx11Screen::setFullscreenStateWorker (0x1405F6073): m_isFullscreen is
        // true iff hr == S_OK when entering, and false iff hr == S_OK when exiting.
        if (Fullscreen != FALSE) {
            if (hr == S_OK) {
                window_ctrl::SetSwapChainExclusive(true);
            } else {
                window_ctrl::SetSwapChainExclusive(false);
                ru::log::Warn(
                    "DisplayHub: SetFullscreenState(TRUE) returned 0x%08lX; keeping windowed state.",
                    static_cast<unsigned long>(hr));
                ru::log::Flush();
            }
        } else if (hr == S_OK) {
            window_ctrl::SetSwapChainExclusive(false);
        }
        return hr;
    }

    if (Fullscreen) {
        // Keep DXGI's real swapchain state honestly windowed in Borderless and Windowed modes
        // (NEVER spoof IDXGISwapChain::GetFullscreenState, which deadlocks dxgi.dll / overlays).
        // Critically, return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (not S_OK) so:
        //   1) 0x1405F6020 keeps [Dx11Screen+0x14] (m_isFullscreen) == 0, AND
        //   2) Dx11RenderDevice::presentScreens (0x1405ECCA7 -> 0x1405ECD41) immediately runs its native
        //      negative-HRESULT rollback on the same frame: clearing DxDisplaySettings.Fullscreen = 0 and
        //      resizing backbuffer (+0x20/+0x24) + UI safe-rect (+0x44/+0x46) back to GetClientRect(hwnd).
        // Returning S_OK previously set m_isFullscreen = 1 and skipped rollback, leaving m_backbuffer/m_uiSafeRect
        // stuck at FullscreenWidthxHeight (e.g. 1920x1080) inside a 2560x1440 HWND, shrinking all UI to 75%.
        HRESULT exitHr = S_OK;
        if (window_ctrl::IsSwapChainExclusive() && (*g_setFullscreenStateHook)) {
            exitHr = g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, FALSE, nullptr);
        }
        if (SUCCEEDED(exitHr)) {
            window_ctrl::SetSwapChainExclusive(false);
        }
        g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);

        DXGI_SWAP_CHAIN_DESC sd{};
        if (pSwapChain && SUCCEEDED(pSwapChain->GetDesc(&sd)) && sd.OutputWindow) {
            window_ctrl::SetSwapChainHwnd(sd.OutputWindow);
            g_cachedBufferWidth.store(static_cast<int>(sd.BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(sd.BufferDesc.Height), std::memory_order_relaxed);
            ru::frostbite::ForceRefreshEngineSettings(sd.OutputWindow);
            if (mode == WindowMode::Borderless) {
                window_ctrl::ApplyBorderlessWindow(
                    sd.OutputWindow,
                    static_cast<int>(sd.BufferDesc.Width),
                    static_cast<int>(sd.BufferDesc.Height),
                    pTarget,
                    true);
            } else {
                const uint32_t desW = g_desiredWindowedWidth.load(std::memory_order_acquire);
                const uint32_t desH = g_desiredWindowedHeight.load(std::memory_order_acquire);
                const int winW = (desW >= 320u) ? static_cast<int>(desW) : static_cast<int>(sd.BufferDesc.Width);
                const int winH = (desH >= 200u) ? static_cast<int>(desH) : static_cast<int>(sd.BufferDesc.Height);
                window_ctrl::ApplyWindowedMode(sd.OutputWindow, winW, winH, true);
            }
        } else {
            ru::frostbite::ForceRefreshEngineSettings(window_ctrl::ResolveGameWindowHwnd());
        }
        ru::log::Debug(
            "DisplayHub: Rejected SetFullscreenState(TRUE) in %s mode (returning DXGI_ERROR_NOT_CURRENTLY_AVAILABLE; exitHr=0x%08lX).",
            mode == WindowMode::Borderless ? "Borderless" : "Windowed",
            static_cast<unsigned long>(exitHr));
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    const HRESULT hr = (*g_setFullscreenStateHook)
                           ? g_setFullscreenStateHook->stdcall<HRESULT>(pSwapChain, FALSE, pTarget)
                           : E_FAIL;
    if (SUCCEEDED(hr)) {
        window_ctrl::SetSwapChainExclusive(false);
    }

    const bool pendingFsExit = g_pendingWindowApplyAfterFsExit.load(std::memory_order_acquire);
    if (const HWND hwnd = window_ctrl::ResolveGameWindowHwnd()) {
        if (mode == WindowMode::Borderless) {
            window_ctrl::ApplyBorderlessWindow(
                hwnd,
                g_cachedBufferWidth.load(std::memory_order_relaxed),
                g_cachedBufferHeight.load(std::memory_order_relaxed),
                pTarget,
                pendingFsExit);
            if (pendingFsExit) {
                g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
                g_fsExitGuardFrames.store(0u, std::memory_order_release);
            }
        } else if (mode == WindowMode::Windowed) {
            const uint32_t desW = g_desiredWindowedWidth.load(std::memory_order_acquire);
            const uint32_t desH = g_desiredWindowedHeight.load(std::memory_order_acquire);
            const int winW = (desW >= 320u) ? static_cast<int>(desW) : g_cachedBufferWidth.load(std::memory_order_relaxed);
            const int winH = (desH >= 200u) ? static_cast<int>(desH) : g_cachedBufferHeight.load(std::memory_order_relaxed);
            window_ctrl::ApplyWindowedMode(hwnd, winW, winH, true);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_ResizeBuffers(
    IDXGISwapChain* pSwapChain,
    UINT BufferCount,
    UINT Width,
    UINT Height,
    DXGI_FORMAT NewFormat,
    UINT SwapChainFlags) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_resizeBuffersHook)
                   ? g_resizeBuffersHook->stdcall<HRESULT>(
                         pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags)
                   : E_FAIL;
    }

    ScopedLowLatencySwapChainTransition lowLatencyGuard(pSwapChain);

    // Preserve any swapchain flags added at creation (e.g. DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING),
    // because NFS14.exe's ResizeBuffers worker (0x1405F5469) hardcodes SwapChainFlags = 2
    // (DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) and aborts via fatalError on INVALID_CALL.
    const UINT addedFlags = g_swapChainAddedFlags.load(std::memory_order_acquire);
    const UINT effectiveFlags = SwapChainFlags | addedFlags;
    const HRESULT hr = (*g_resizeBuffersHook)
                           ? g_resizeBuffersHook->stdcall<HRESULT>(
                                 pSwapChain, BufferCount, Width, Height, NewFormat, effectiveFlags)
                           : E_FAIL;
    if (SUCCEEDED(hr) && Width >= 320u && Height >= 200u) {
        g_cachedBufferWidth.store(static_cast<int>(Width), std::memory_order_relaxed);
        g_cachedBufferHeight.store(static_cast<int>(Height), std::memory_order_relaxed);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_ResizeTarget(
    IDXGISwapChain* pSwapChain,
    const DXGI_MODE_DESC* pNewTargetParameters) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_resizeTargetHook)
                   ? g_resizeTargetHook->stdcall<HRESULT>(pSwapChain, pNewTargetParameters)
                   : E_FAIL;
    }

    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;
    if (mode == WindowMode::Fullscreen) {
        ScopedLowLatencySwapChainTransition lowLatencyGuard(pSwapChain);
        return (*g_resizeTargetHook)
                   ? g_resizeTargetHook->stdcall<HRESULT>(pSwapChain, pNewTargetParameters)
                   : S_OK;
    }

    if (mode == WindowMode::Borderless) {
        if (const HWND hwnd = window_ctrl::ResolveGameWindowHwnd()) {
            const int reqW = pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Width) : 0;
            const int reqH = pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Height) : 0;
            window_ctrl::ApplyBorderlessWindow(hwnd, reqW, reqH, nullptr);
        }
        return S_OK;
    }

    // WindowMode::Windowed: route through deadlock-free DispatchWindowStyleAndPos instead of
    // g_origResizeTarget (which invokes synchronous cross-thread SetWindowPos from Dx11Render).
    if (const HWND hwnd = window_ctrl::ResolveGameWindowHwnd()) {
        const bool consumedExit = g_pendingWindowApplyAfterFsExit.exchange(false, std::memory_order_acq_rel);
        const bool inExitGuard  = (g_fsExitGuardFrames.load(std::memory_order_acquire) > 0u);
        if (consumedExit || inExitGuard) {
            const uint32_t desW = g_desiredWindowedWidth.load(std::memory_order_acquire);
            const uint32_t desH = g_desiredWindowedHeight.load(std::memory_order_acquire);
            const int winW = (desW >= 320u)
                                 ? static_cast<int>(desW)
                                 : (pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Width) : 1280);
            const int winH = (desH >= 200u)
                                 ? static_cast<int>(desH)
                                 : (pNewTargetParameters ? static_cast<int>(pNewTargetParameters->Height) : 720);
            window_ctrl::ApplyWindowedMode(hwnd, winW, winH, true);
        } else if (pNewTargetParameters &&
                   pNewTargetParameters->Width >= 320u &&
                   pNewTargetParameters->Height >= 200u) {
            window_ctrl::ApplyWindowedMode(
                hwnd,
                static_cast<int>(pNewTargetParameters->Width),
                static_cast<int>(pNewTargetParameters->Height),
                false);
        }
    }
    return S_OK;
}

// Safety net on the Dx11Render thread: in windowed / Borderless / Modern Flip Fullscreen modes,
// UICppScreen::setupViewport (0x14037C8B0) pairs Dx11Screen+0x28/+0x2C (GetClientRect) with
// Dx11Screen+0x44/+0x46 (m_uiSafeRect = m_backbufferWidth/Height). If backbuffer dimensions ever
// drift out of sync with the live client rect without a WM_SIZE, arm [Dx11Screen+0x1A] (m_needResize)
// so Dx11RenderDevice::presentScreens (0x1405ECD88 -> 0x1405F44A0) cleanly resizes on the next frame.
void SyncWindowedDx11ScreenDimensionsSeh(
    IDXGISwapChain* pSwapChain,
    HWND hwnd,
    bool& outTriggeredResize,
    uint32_t& outOldW,
    uint32_t& outOldH,
    uint32_t& outNewW,
    uint32_t& outNewH) noexcept {
    outTriggeredResize = false;
    if (!pSwapChain || !hwnd || !ru::mem::IsMainExecutableRivalsX64()) {
        return;
    }

    __try {
        const uintptr_t dev = *reinterpret_cast<const uintptr_t*>(kDx11RenderDeviceGlobalPtr);
        if (dev < 0x10000ULL || dev > 0x00007FFFFFFEFFFFULL) {
            return;
        }
        const uint32_t screenCount = *reinterpret_cast<const uint32_t*>(dev + 0x30ULL);
        const uintptr_t screens = *reinterpret_cast<const uintptr_t*>(dev + 0x38ULL);
        if (screenCount == 0u || screenCount > 8u ||
            screens < 0x10000ULL || screens > 0x00007FFFFFFEFFFFULL) {
            return;
        }
        for (uint32_t i = 0u; i < screenCount; ++i) {
            auto* scr = reinterpret_cast<uint8_t*>(screens + static_cast<uintptr_t>(i) * 0xF0ULL);
            const auto scrHwnd = *reinterpret_cast<const HWND*>(scr + 0x00ULL);
            const auto scrSwap = *reinterpret_cast<IDXGISwapChain* const*>(scr + 0xB0ULL);
            if (scrHwnd != hwnd || scrSwap != pSwapChain) {
                continue;
            }
            const uint8_t isFs = *reinterpret_cast<const uint8_t*>(scr + 0x14ULL);
            if (isFs != 0u) {
                break;
            }
            const uint32_t bbW  = *reinterpret_cast<const uint32_t*>(scr + 0x20ULL);
            const uint32_t bbH  = *reinterpret_cast<const uint32_t*>(scr + 0x24ULL);
            const uint32_t winW = *reinterpret_cast<const uint32_t*>(scr + 0x28ULL);
            const uint32_t winH = *reinterpret_cast<const uint32_t*>(scr + 0x2CULL);
            if (winW >= 320u && winH >= 200u && winW <= 16384u && winH <= 16384u) {
                if (bbW != winW || bbH != winH) {
                    auto* needResize = reinterpret_cast<uint8_t*>(scr + 0x1AULL);
                    if (*needResize == 0u) {
                        *needResize = 1u;
                        outTriggeredResize = true;
                        outOldW = bbW;
                        outOldH = bbH;
                        outNewW = winW;
                        outNewH = winH;
                    }
                } else {
                    auto* safeX = reinterpret_cast<uint16_t*>(scr + 0x40ULL);
                    auto* safeY = reinterpret_cast<uint16_t*>(scr + 0x42ULL);
                    auto* safeW = reinterpret_cast<uint16_t*>(scr + 0x44ULL);
                    auto* safeH = reinterpret_cast<uint16_t*>(scr + 0x46ULL);
                    const auto targetW = static_cast<uint16_t>(bbW);
                    const auto targetH = static_cast<uint16_t>(bbH);
                    if (*safeX != 0u || *safeY != 0u || *safeW != targetW || *safeH != targetH) {
                        *reinterpret_cast<uint8_t*>(scr + 0x38ULL) = 0u;
                        *safeX = 0u;
                        *safeY = 0u;
                        *safeW = targetW;
                        *safeH = targetH;
                    }
                }
            }
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

HRESULT STDMETHODCALLTYPE Hooked_Present(
    IDXGISwapChain* pSwapChain,
    UINT SyncInterval,
    UINT Flags) {
    const IDXGISwapChain* primary = g_primarySwapChain.load(std::memory_order_acquire);
    const bool isPrimary = (primary == nullptr || pSwapChain == primary);
    if (!isPrimary) {
        return (*g_presentHook)
                   ? g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags)
                   : E_FAIL;
    }

    if (!g_probedFsrCapabilities.load(std::memory_order_acquire) && pSwapChain != nullptr) {
        ID3D11Device* d3d11Dev = nullptr;
        if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11Dev))) &&
            d3d11Dev != nullptr) {
            StartAsyncProbeFsrDx12Support(d3d11Dev);
            d3d11Dev->Release();
            g_probedFsrCapabilities.store(true, std::memory_order_release);
        }
    }

    const HWND cachedHwnd = window_ctrl::GetCachedSwapChainHwnd();
    if (cachedHwnd != nullptr) {
        window_ctrl::EnsureGameWindowSubclassed(cachedHwnd);
        if (!window_ctrl::IsInitialBootFocusDone() && (Flags & DXGI_PRESENT_TEST) == 0) {
            window_ctrl::RequestInitialBootFocusIfNeeded(cachedHwnd);
        }
    }
    if ((Flags & DXGI_PRESENT_TEST) == 0) {
        ru::diag::NotifyPresentFrame(cachedHwnd);
        ru::events::DispatchPresentFrame();
        if (!window_ctrl::IsSwapChainExclusive()) {
            uint32_t guard = g_fsExitGuardFrames.load(std::memory_order_relaxed);
            while (guard > 0u) {
                if (g_fsExitGuardFrames.compare_exchange_weak(
                        guard, guard - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    if (guard == 1u) {
                        g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
                    }
                    break;
                }
            }
        }
    }

    if (ConsumeFsrProbeCompletionDirty()) {
        ru::frostbite::ForceRefreshEngineSettings(cachedHwnd);
    }
    ru::frostbite::RefreshEngineSettings(cachedHwnd);

    const Config cfg = ru::Config::Get();
    if (cfg.windowMode == WindowMode::Fullscreen &&
        !window_ctrl::IsSwapChainExclusive() &&
        window_ctrl::IsPendingFullscreenMinimize() &&
        cachedHwnd && IsWindow(cachedHwnd) && !IsIconic(cachedHwnd) &&
        !ru::state::IsGameWindowForeground()) {
        // Frostbite's presentScreens (0x1405ECCBD) just exited exclusive fullscreen on focus loss
        // without minimizing (MakeWindowAssociation(hwnd, 7) suppresses DXGI auto-minimize).
        // Wake Hooked_GameWndProc on the window owner thread to minimize cleanly to the taskbar.
        PostMessageW(cachedHwnd, WM_NULL, 0, 0);
    }

    if (cfg.windowMode != WindowMode::Fullscreen &&
        !window_ctrl::IsSwapChainExclusive() &&
        cachedHwnd && (Flags & DXGI_PRESENT_TEST) == 0 &&
        IsWindow(cachedHwnd) && !IsIconic(cachedHwnd)) {
        bool triggeredResize = false;
        uint32_t oldW = 0u, oldH = 0u, newW = 0u, newH = 0u;
        SyncWindowedDx11ScreenDimensionsSeh(
            pSwapChain, cachedHwnd, triggeredResize, oldW, oldH, newW, newH);
        if (triggeredResize) {
            ru::log::Debug(
                "DisplayHub: Armed Dx11Screen resize sync (%ux%u -> %ux%u) to keep backbuffer and UI viewport aligned.",
                oldW, oldH, newW, newH);
        }
    }

    if (cfg.windowMode == WindowMode::Borderless &&
        cachedHwnd && (Flags & DXGI_PRESENT_TEST) == 0) {
        const ULONGLONG now = GetTickCount64();
        ULONGLONG nextTick = g_nextWindowStyleCheckTick.load(std::memory_order_relaxed);
        if (now >= nextTick &&
            g_nextWindowStyleCheckTick.compare_exchange_strong(
                nextTick, now + 1000ULL, std::memory_order_relaxed, std::memory_order_relaxed)) {
            if (IsWindow(cachedHwnd) && !IsIconic(cachedHwnd)) {
                const LONG_PTR style = GetWindowLongPtrW(cachedHwnd, GWL_STYLE);
                if ((style & (WS_CAPTION | WS_THICKFRAME)) != 0) {
                    window_ctrl::ApplyBorderlessWindow(
                        cachedHwnd,
                        g_cachedBufferWidth.load(std::memory_order_relaxed),
                        g_cachedBufferHeight.load(std::memory_order_relaxed),
                        nullptr);
                }
            }
        }
    }

    const UINT desiredSyncInterval = cfg.vsync ? 1u : 0u;
    if ((Flags & DXGI_PRESENT_TEST) == 0) {
        if (!g_loggedPresentVsync.exchange(true, std::memory_order_relaxed)) {
            ru::log::Info(
                "DisplayHub: enforcing VSync=%u (game requested %u).",
                desiredSyncInterval,
                SyncInterval);
        }
        SyncInterval = desiredSyncInterval;
    }

    bool addedTearingFlag = false;
    if (SyncInterval == 0u &&
        (Flags & DXGI_PRESENT_TEST) == 0u &&
        (Flags & DXGI_PRESENT_ALLOW_TEARING) == 0u &&
        g_swapChainAllowTearing.load(std::memory_order_acquire) &&
        !window_ctrl::IsSwapChainExclusive() &&
        ru::state::IsGameWindowForeground()) {
        Flags |= DXGI_PRESENT_ALLOW_TEARING;
        addedTearingFlag = true;
        if (!g_loggedTearingPresent.exchange(true, std::memory_order_relaxed)) {
            ru::log::Info("DisplayHub: tearing enabled (VSync=0, Flip Model).");
        }
    }

    if ((Flags & DXGI_PRESENT_TEST) == 0u) {
        ru::events::DispatchPresentSwapChain(pSwapChain, true);
    }
    SyncAntiLag2StateBeforePresent(pSwapChain);
    const bool markedReflexPresent =
        ((Flags & DXGI_PRESENT_TEST) == 0u) && NotifyNvidiaReflexPresentStart();
    HRESULT hr = (*g_presentHook)
                     ? g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags)
                     : E_FAIL;
    if (addedTearingFlag && hr == DXGI_ERROR_INVALID_CALL && (*g_presentHook)) {
        // Defensive fallback if an OS/Alt+Tab/overlay fullscreen transition desynced g_isSwapChainExclusive.
        if (!g_loggedTearingRetryFallback.exchange(true, std::memory_order_relaxed)) {
            ru::log::Debug("DisplayHub: Present with DXGI_PRESENT_ALLOW_TEARING returned DXGI_ERROR_INVALID_CALL; retrying without tearing.");
        }
        hr = g_presentHook->stdcall<HRESULT>(pSwapChain, SyncInterval, Flags & ~DXGI_PRESENT_ALLOW_TEARING);
    }
    if ((Flags & DXGI_PRESENT_TEST) == 0u) {
        const bool deviceLost =
            (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG);
        if (deviceLost && !g_loggedDeviceRemoved.exchange(true, std::memory_order_acq_rel)) {
            HRESULT reason = S_OK;
            ID3D11Device* dev = nullptr;
            if (pSwapChain && SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
                reason = dev->GetDeviceRemovedReason();
                dev->Release();
            }
            ru::log::Error(
                "DisplayHub: IDXGISwapChain::Present failed with 0x%08lX (DeviceRemovedReason=0x%08lX).",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long>(reason));
            LogFsrDx12DeviceRemovedDiagnostics(
                "DisplayHub::Present",
                static_cast<long>(reason != S_OK ? reason : hr));
            ru::log::Flush();
        }
        SetAntiLag2PresentOccluded(hr == DXGI_STATUS_OCCLUDED || deviceLost);
    }
    SyncAntiLag2StateAfterPresent(pSwapChain);
    if ((Flags & DXGI_PRESENT_TEST) == 0u) {
        ru::events::DispatchPresentSwapChain(pSwapChain, false);
    }
    if (markedReflexPresent) {
        NotifyNvidiaReflexPresentEnd();
    }
    return hr;
}

void HookSwapChainVtable(IDXGISwapChain* pSwapChain) {
    if (!pSwapChain) {
        return;
    }

    ScopedDxgiHookLock lock;
    if (g_swapChainVtableHooked || !g_installed.load(std::memory_order_acquire)) {
        return;
    }

    auto** vtable = *reinterpret_cast<void***>(pSwapChain);
    if (!vtable) {
        return;
    }

    // Hook Present (slot 8), SetFullscreenState (slot 10), ResizeBuffers (slot 13), and ResizeTarget (slot 14).
    // NEVER hook GetFullscreenState (slot 11): dxgi.dll, IGO64.dll (EA App overlay), and amdxx64.dll
    // query GetFullscreenState internally during Present/ResizeBuffers and lock up when lied to.
    void* presentTarget      = vtable[8];
    void* setFsTarget        = vtable[10];
    void* resizeBuffersSlot13 = vtable[13];
    void* resizeTargetSlot14 = vtable[14];

    bool ok = true;
    ok = InstallDisplayHubInlineHook(presentTarget, reinterpret_cast<void*>(&Hooked_Present), g_presentHook, "DisplayHub::Present") && ok;
    ok = InstallDisplayHubInlineHook(setFsTarget, reinterpret_cast<void*>(&Hooked_SetFullscreenState), g_setFullscreenStateHook, "DisplayHub::SetFullscreenState") && ok;
    ok = InstallDisplayHubInlineHook(resizeBuffersSlot13, reinterpret_cast<void*>(&Hooked_ResizeBuffers), g_resizeBuffersHook, "DisplayHub::ResizeBuffers") && ok;
    ok = InstallDisplayHubInlineHook(resizeTargetSlot14, reinterpret_cast<void*>(&Hooked_ResizeTarget), g_resizeTargetHook, "DisplayHub::ResizeTarget") && ok;

    g_swapChainVtableHooked = true;
    if (ok) {
        ru::log::Debug("DisplayHub: hooked IDXGISwapChain (Present/SetFullscreenState/ResizeBuffers/ResizeTarget).");
    } else {
        ru::log::Warn("DisplayHub: Partial failure hooking IDXGISwapChain vtable slots.");
    }
}

bool QueryDxgiTearingSupport(IDXGIFactory* pFactory) noexcept {
    if (!pFactory) {
        return false;
    }
    IDXGIFactory5* factory5 = nullptr;
    if (FAILED(pFactory->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&factory5))) || !factory5) {
        return false;
    }
    BOOL allowTearing = FALSE;
    const HRESULT hr = factory5->CheckFeatureSupport(
        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing));
    factory5->Release();
    return SUCCEEDED(hr) && allowTearing != FALSE;
}

void ConfigureDxgiMaxFrameLatency(IUnknown* pDevice) noexcept {
    if (!pDevice) {
        return;
    }
    IDXGIDevice1* dxgiDevice1 = nullptr;
    if (FAILED(pDevice->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDevice1))) || !dxgiDevice1) {
        return;
    }
    // Align DXGI's present queue with Frostbite's RenderAheadLimit=2 instead of Windows' default 3.
    const HRESULT hr = dxgiDevice1->SetMaximumFrameLatency(2u);
    dxgiDevice1->Release();
    if (SUCCEEDED(hr)) {
        ru::log::Debug("DisplayHub: Set IDXGIDevice1::SetMaximumFrameLatency(2).");
    } else {
        ru::log::Debug("DisplayHub: IDXGIDevice1::SetMaximumFrameLatency(2) returned hr=0x%08lX.",
                       static_cast<unsigned long>(hr));
    }
}

HRESULT STDMETHODCALLTYPE Hooked_CreateSwapChain(
    IDXGIFactory* pFactory,
    IUnknown* pDevice,
    DXGI_SWAP_CHAIN_DESC* pDesc,
    IDXGISwapChain** ppSwapChain) {
    const HWND gamePrimaryHwnd = window_ctrl::ReadPrimaryGameHwndSeh();
    const bool matchesGamePrimaryHwnd =
        (pDesc != nullptr && pDesc->OutputWindow != nullptr &&
         gamePrimaryHwnd != nullptr && pDesc->OutputWindow == gamePrimaryHwnd);
    const HWND existingHwnd = window_ctrl::GetCachedSwapChainHwnd();
    const bool hasValidExistingHwnd = (existingHwnd != nullptr && IsWindow(existingHwnd) != FALSE);
    const bool isExplicitSmallProbe =
        (pDesc != nullptr) &&
        ((pDesc->BufferDesc.Width > 0u && pDesc->BufferDesc.Width < 320u) ||
         (pDesc->BufferDesc.Height > 0u && pDesc->BufferDesc.Height < 200u));
    const bool isDifferentHwnd =
        (pDesc != nullptr && pDesc->OutputWindow != nullptr) &&
        ((gamePrimaryHwnd != nullptr && pDesc->OutputWindow != gamePrimaryHwnd) ||
         (hasValidExistingHwnd && pDesc->OutputWindow != existingHwnd));
    const bool isDummyOrSecondary =
        (pDesc == nullptr) ||
        (!matchesGamePrimaryHwnd && (isExplicitSmallProbe || isDifferentHwnd));
    if (isDummyOrSecondary) {
        if (pDesc != nullptr) {
            ru::log::Debug(
                "DisplayHub: Passing through secondary/dummy swapchain creation (%ux%u, hwnd=0x%llX).",
                pDesc->BufferDesc.Width,
                pDesc->BufferDesc.Height,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pDesc->OutputWindow)));
        }
        return (*g_createSwapChainHook)
                   ? g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, pDesc, ppSwapChain)
                   : E_FAIL;
    }

    HRESULT hr = E_FAIL;
    const Config cfg = ru::Config::Get();
    const WindowMode mode = cfg.windowMode;

    {
        DXGI_SWAP_CHAIN_DESC localDesc = *pDesc;

        if (mode != WindowMode::Fullscreen) {
            // Keep DXGI windowed in Borderless and Windowed modes.
            localDesc.Windowed = TRUE;

            const bool initialBootActivate = !window_ctrl::IsInitialBootFocusDone();
            if (mode == WindowMode::Borderless) {
                window_ctrl::ApplyBorderlessWindow(
                    localDesc.OutputWindow,
                    static_cast<int>(localDesc.BufferDesc.Width),
                    static_cast<int>(localDesc.BufferDesc.Height),
                    nullptr,
                    false,
                    initialBootActivate);
            } else {
                window_ctrl::ApplyWindowedMode(
                    localDesc.OutputWindow,
                    static_cast<int>(localDesc.BufferDesc.Width),
                    static_cast<int>(localDesc.BufferDesc.Height),
                    false,
                    initialBootActivate);
            }
        }

        // Upgrade legacy BitBlt DISCARD swapchains to DXGI_SWAP_EFFECT_FLIP_DISCARD (+ ALLOW_TEARING
        // when supported) for Independent Flip / DWM bypass and lower latency. Keep BufferCount=3
        // (TripleBufferingEnable=1) intact so Flip Model never stalls against scanout under RenderAheadLimit=2.
        const bool wantFlipModel = cfg.useFlipModel;
        const bool canTryFlip =
            wantFlipModel &&
            localDesc.Windowed != FALSE &&
            localDesc.SampleDesc.Count <= 1u &&
            localDesc.BufferCount >= 2u &&
            (localDesc.SwapEffect == DXGI_SWAP_EFFECT_DISCARD ||
             localDesc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL);
        const bool tearingSupported =
            canTryFlip && (mode != WindowMode::Fullscreen) && QueryDxgiTearingSupport(pFactory);

        bool usedFlipModel = false;
        bool usedAllowTearing = false;
        UINT acceptedAddedFlags = 0u;

        if (*g_createSwapChainHook) {
            if (canTryFlip) {
                DXGI_SWAP_CHAIN_DESC flipDesc = localDesc;
                flipDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                if (tearingSupported) {
                    flipDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                }

                hr = g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, &flipDesc, ppSwapChain);
                if (SUCCEEDED(hr)) {
                    usedFlipModel = true;
                    usedAllowTearing = tearingSupported;
                    acceptedAddedFlags = tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
                } else if (tearingSupported) {
                    ru::log::Debug(
                        "DisplayHub: FLIP_DISCARD+ALLOW_TEARING CreateSwapChain failed (hr=0x%08lX); retrying FLIP_DISCARD without ALLOW_TEARING.",
                        static_cast<unsigned long>(hr));
                    flipDesc.Flags = localDesc.Flags;
                    hr = g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, &flipDesc, ppSwapChain);
                    if (SUCCEEDED(hr)) {
                        usedFlipModel = true;
                    }
                }
            }

            if (FAILED(hr)) {
                if (canTryFlip) {
                    ru::log::Warn(
                        "DisplayHub: FLIP_DISCARD CreateSwapChain failed (hr=0x%08lX); falling back to legacy swap effect.",
                        static_cast<unsigned long>(hr));
                }
                hr = g_createSwapChainHook->stdcall<HRESULT>(pFactory, pDevice, &localDesc, ppSwapChain);
            }
        }

        if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
            g_primarySwapChain.store(*ppSwapChain, std::memory_order_release);
            g_swapChainFlipModel.store(usedFlipModel, std::memory_order_release);
            g_swapChainAllowTearing.store(usedAllowTearing, std::memory_order_release);
            g_swapChainAddedFlags.store(acceptedAddedFlags, std::memory_order_release);
            g_loggedTearingPresent.store(false, std::memory_order_relaxed);
            g_loggedTearingRetryFallback.store(false, std::memory_order_relaxed);
            window_ctrl::SetSwapChainExclusive(
                mode == WindowMode::Fullscreen && localDesc.Windowed == FALSE);

            ConfigureDxgiMaxFrameLatency(pDevice);
            if (pDevice != nullptr) {
                ID3D11Device* d3d11Dev = nullptr;
                if (SUCCEEDED(pDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11Dev))) &&
                    d3d11Dev != nullptr) {
                    StartAsyncProbeFsrDx12Support(d3d11Dev);
                    d3d11Dev->Release();
                    g_probedFsrCapabilities.store(true, std::memory_order_release);
                }
            }
            const bool amdAsyncStarted = StartAsyncInitAntiLag2(pDevice);
            if (!amdAsyncStarted && TryInitNvidiaReflex(pDevice)) {
                ru::frostbite::ForceRefreshEngineSettings(localDesc.OutputWindow);
            }

            const char* modeLabel = (mode == WindowMode::Borderless)
                                        ? "borderless windowed"
                                        : (mode == WindowMode::Windowed ? "windowed" : "fullscreen");
            ru::log::Info(
                "DisplayHub: created %s swapchain (%ux%u, buffers=%u, %s, tearing=%d).",
                modeLabel,
                localDesc.BufferDesc.Width,
                localDesc.BufferDesc.Height,
                localDesc.BufferCount,
                usedFlipModel ? "FLIP_DISCARD" : "DISCARD",
                usedAllowTearing ? 1 : 0);
        }
    }

    if (pDesc->OutputWindow) {
        window_ctrl::SetSwapChainHwnd(pDesc->OutputWindow);
        if (pDesc->BufferDesc.Width >= 320u && pDesc->BufferDesc.Height >= 200u) {
            g_cachedBufferWidth.store(static_cast<int>(pDesc->BufferDesc.Width), std::memory_order_relaxed);
            g_cachedBufferHeight.store(static_cast<int>(pDesc->BufferDesc.Height), std::memory_order_relaxed);
        }
        window_ctrl::EnsureGameWindowSubclassed(pDesc->OutputWindow);
        if (SUCCEEDED(hr) && mode == WindowMode::Fullscreen) {
            window_ctrl::RequestFullscreenTaskbarStyleOnOwnerThread(pDesc->OutputWindow);
        }
        if (SUCCEEDED(hr) && !window_ctrl::IsInitialBootFocusDone()) {
            window_ctrl::RequestInitialBootFocusIfNeeded(pDesc->OutputWindow);
        }
    }

    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HookSwapChainVtable(*ppSwapChain);
    }

    return hr;
}

void HookFactoryVtable(void* pFactory) {
    if (!pFactory) {
        return;
    }
    ScopedDxgiHookLock lock;
    if (g_factoryVtableHooked || !g_installed.load(std::memory_order_acquire)) {
        return;
    }

    auto** vtable = *reinterpret_cast<void***>(pFactory);
    if (!vtable) {
        return;
    }

    void* createSwapChainTarget = vtable[10];
    if (InstallDisplayHubInlineHook(
            createSwapChainTarget,
            reinterpret_cast<void*>(&Hooked_CreateSwapChain),
            g_createSwapChainHook,
            "DisplayHub::CreateSwapChain")) {
        g_factoryVtableHooked = true;
        ru::log::Debug("DisplayHub: Hooked IDXGIFactory::CreateSwapChain.");
    } else {
        ru::log::Warn("DisplayHub: Failed to hook IDXGIFactory::CreateSwapChain.");
    }
}

HRESULT WINAPI Hooked_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    const HRESULT hr = (*g_createDXGIFactoryHook)
                           ? g_createDXGIFactoryHook->stdcall<HRESULT>(riid, ppFactory)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

HRESULT WINAPI Hooked_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    const HRESULT hr = (*g_createDXGIFactory1Hook)
                           ? g_createDXGIFactory1Hook->stdcall<HRESULT>(riid, ppFactory)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        HookFactoryVtable(*ppFactory);
    }
    return hr;
}

void ApplyWindowAndVSyncConfig(uint32_t targetWidth, uint32_t targetHeight) {
    g_loggedPresentVsync.store(false, std::memory_order_relaxed);

    const Config cfg = ru::Config::Get();
    const HWND hwnd = window_ctrl::ResolveGameWindowHwnd();

    uint32_t resW = (targetWidth >= 320u && targetWidth <= 16384u) ? targetWidth : 0u;
    uint32_t resH = (targetHeight >= 200u && targetHeight <= 16384u) ? targetHeight : 0u;

    if (resW == 0u || resH == 0u) {
        uint32_t gstW = 0u;
        uint32_t gstH = 0u;
        if (window_ctrl::TryReadGstRenderResolutionSeh(gstW, gstH)) {
            resW = gstW;
            resH = gstH;
        }
    }
    if (resW == 0u || resH == 0u) {
        uint32_t dxW = 0u;
        uint32_t dxH = 0u;
        if (window_ctrl::SyncDxDisplaySettingsResolutionSeh(dxW, dxH, false)) {
            resW = dxW;
            resH = dxH;
        }
    }
    if (resW == 0u || resH == 0u) {
        const int bufW = g_cachedBufferWidth.load(std::memory_order_relaxed);
        const int bufH = g_cachedBufferHeight.load(std::memory_order_relaxed);
        if (bufW >= 320 && bufH >= 200) {
            resW = static_cast<uint32_t>(bufW);
            resH = static_cast<uint32_t>(bufH);
        } else {
            RECT monRect{};
            RECT workRect{};
            window_ctrl::GetMonitorBoundsForWindow(hwnd, nullptr, monRect, workRect);
            resW = static_cast<uint32_t>(std::max<LONG>(1280, monRect.right - monRect.left));
            resH = static_cast<uint32_t>(std::max<LONG>(720, monRect.bottom - monRect.top));
        }
    }

    g_desiredWindowedWidth.store(resW, std::memory_order_release);
    g_desiredWindowedHeight.store(resH, std::memory_order_release);

    uint32_t syncW = resW;
    uint32_t syncH = resH;
    (void)window_ctrl::SyncDxDisplaySettingsResolutionSeh(syncW, syncH, true);

    if (!hwnd) {
        ru::frostbite::RequestImmediateSettingsSync();
        return;
    }

    const bool wasExclusive = window_ctrl::IsSwapChainExclusive();

    if (cfg.windowMode == WindowMode::Windowed) {
        window_ctrl::ClearPendingFullscreenFlags();
        ru::frostbite::RequestImmediateSettingsSync();
        if (wasExclusive) {
            // Let Frostbite's Dx11Render thread (0x1405ECCCB) exit exclusive fullscreen cleanly
            // so [Dx11Screen+0x14] stays in sync; Hooked_SetFullscreenState / Hooked_ResizeTarget
            // immediately apply window_ctrl::ApplyWindowedMode(hwnd, resW, resH, true).
            g_fsExitGuardFrames.store(2u, std::memory_order_release);
            g_pendingWindowApplyAfterFsExit.store(true, std::memory_order_release);
        } else {
            g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
            g_fsExitGuardFrames.store(0u, std::memory_order_release);
            window_ctrl::ApplyWindowedMode(hwnd, static_cast<int>(resW), static_cast<int>(resH), true);
        }
        return;
    }

    if (cfg.windowMode == WindowMode::Borderless) {
        window_ctrl::ClearPendingFullscreenFlags();
        ru::frostbite::RequestImmediateSettingsSync();
        if (wasExclusive) {
            // Let Frostbite's Dx11Render thread (0x1405ECCCB) exit exclusive fullscreen cleanly
            // so [Dx11Screen+0x14] stays in sync; Hooked_SetFullscreenState immediately applies
            // window_ctrl::ApplyBorderlessWindow(hwnd, resW, resH, nullptr, true).
            g_fsExitGuardFrames.store(2u, std::memory_order_release);
            g_pendingWindowApplyAfterFsExit.store(true, std::memory_order_release);
        } else {
            g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
            g_fsExitGuardFrames.store(0u, std::memory_order_release);
            window_ctrl::ApplyBorderlessWindow(hwnd, static_cast<int>(resW), static_cast<int>(resH), nullptr, true);
        }
        return;
    }

    // True Exclusive Fullscreen (hardware mode switching): stage resolution and strip window
    // borders synchronously BEFORE signaling DxDisplaySettings.Fullscreen (+0x71) == 1 so
    // Dx11Render never starts ResizeTarget/SetFullscreenState against stale dimensions or a
    // racing threadpool SetWindowPos.
    window_ctrl::ClearPendingAsyncWindowPos();
    g_pendingWindowApplyAfterFsExit.store(false, std::memory_order_release);
    window_ctrl::ClearPendingFullscreenTaskbarStyle();
    g_fsExitGuardFrames.store(0u, std::memory_order_release);
    if (!wasExclusive && !IsIconic(hwnd)) {
        if (GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) {
            RECT monRect{};
            RECT workRect{};
            window_ctrl::GetMonitorBoundsForWindow(hwnd, nullptr, monRect, workRect);
            const int monW = std::max<int>(static_cast<int>(resW), monRect.right - monRect.left);
            const int monH = std::max<int>(static_cast<int>(resH), monRect.bottom - monRect.top);

            const LONG_PTR curStyle   = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR curExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            LONG_PTR desiredStyle     = 0;
            LONG_PTR desiredExStyle   = 0;
            (void)window_ctrl::ComputeFullscreenTaskbarStyles(curStyle, curExStyle, true, desiredStyle, desiredExStyle);

            if (curStyle != desiredStyle) {
                SetWindowLongPtrW(hwnd, GWL_STYLE, desiredStyle);
            }
            if (curExStyle != desiredExStyle) {
                SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredExStyle);
            }
            SetWindowPos(
                hwnd,
                nullptr,
                monRect.left,
                monRect.top,
                monW,
                monH,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        } else {
            window_ctrl::RequestFullscreenTaskbarStyleOnOwnerThread(hwnd);
        }
    }
    ru::log::Info("DisplayHub: switching to Exclusive Fullscreen (%ux%u).", resW, resH);
    ru::log::Flush();
    ru::frostbite::RequestImmediateSettingsSync();
}

} // namespace

void InstallDisplayHub() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    window_ctrl::SetDisplayHubInstalled(true);
    window_ctrl::InitWindowModeController();
    ru::events::SetApplyWindowAndVSyncCallback(&ApplyWindowAndVSyncConfig);
    ru::events::RegisterOnCleanExit(&window_ctrl::ShutdownWindowModeController);

    // Always hook DXGI factory creation so IDXGISwapChain::Present enforces VSync,
    // SettingsManager sync, and live WindowMode switching regardless of startup mode.
    {
        if (CreateApiHook(
                L"dxgi.dll",
                "CreateDXGIFactory",
                reinterpret_cast<void*>(&Hooked_CreateDXGIFactory),
                g_createDXGIFactoryHook,
                "DisplayHub::CreateDXGIFactory",
                true)) {
            ru::log::Debug("DisplayHub: Hooked dxgi.dll!CreateDXGIFactory.");
        } else {
            ru::log::Warn("DisplayHub: Failed to hook dxgi.dll!CreateDXGIFactory.");
        }

        if (CreateApiHook(
                L"dxgi.dll",
                "CreateDXGIFactory1",
                reinterpret_cast<void*>(&Hooked_CreateDXGIFactory1),
                g_createDXGIFactory1Hook,
                "DisplayHub::CreateDXGIFactory1",
                true)) {
            ru::log::Debug("DisplayHub: Hooked dxgi.dll!CreateDXGIFactory1.");
        } else {
            ru::log::Warn("DisplayHub: Failed to hook dxgi.dll!CreateDXGIFactory1.");
        }
    }

    // Hook fb::DxRenderer::driverError (0x1405EC080) to capture device-removed reasons and
    // D3D12 DRED breadcrumbs before Frostbite displays its modal dialog and exits.
    if (!g_driverErrorHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigDriverError[16] = {
            0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
            0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x60,
        };
        if (ru::hooks::VerifyFunctionPdata(kAddrDxRendererDriverError, kAddrDxRendererDriverErrorEnd, "DxRenderer::driverError", true) &&
            ru::mem::IsMemoryReadable(kAddrDxRendererDriverError, sizeof(kSigDriverError)) &&
            std::memcmp(
                reinterpret_cast<const void*>(kAddrDxRendererDriverError),
                kSigDriverError,
                sizeof(kSigDriverError)) == 0) {
            if (InstallDisplayHubInlineHook(
                    reinterpret_cast<void*>(kAddrDxRendererDriverError),
                    reinterpret_cast<void*>(&Hooked_DxRendererDriverError),
                    g_driverErrorHook,
                    "DisplayHub::DxRendererDriverError")) {
                g_driverErrorHooked = true;
                ru::log::Debug("DisplayHub: Hooked DxRenderer::driverError at 0x%llX.",
                              static_cast<unsigned long long>(kAddrDxRendererDriverError));
            } else {
                ru::log::Warn("DisplayHub: Failed to hook DxRenderer::driverError at 0x%llX.",
                              static_cast<unsigned long long>(kAddrDxRendererDriverError));
            }
        } else {
            ru::log::Warn("DisplayHub: .pdata or prologue mismatch at 0x%llX; skipping driverError logger.",
                          static_cast<unsigned long long>(kAddrDxRendererDriverError));
        }
    }

    // Hook presentScreens post-SetFullscreenState(TRUE) check sites (0x1405ECCA5 & 0x1405ECC56)
    // so Flip Model swapchains execute 0x1405F44A0 (ResizeBuffers + RTV rebuild) immediately after
    // entering true exclusive fullscreen (preventing permanent frozen frame on Alt-Tab refocus).
    if (!g_postEnterFsHooked && ru::mem::IsMainExecutableRivalsX64()) {
        static constexpr uint8_t kSigPostEnterFs[8] = {
            0x85, 0xC0, 0x0F, 0x89, 0xAA, 0x00, 0x00, 0x00,
        };
        static constexpr uint8_t kSigPostMonitorSwitchFs[8] = {
            0x85, 0xC0, 0x0F, 0x89, 0x35, 0x01, 0x00, 0x00,
        };
        const bool pdataOk =
            ru::hooks::VerifyFunctionPdata(kAddrPresentScreens, kAddrPresentScreensEnd, "presentScreens", true) &&
            ru::hooks::VerifyFunctionPdata(
                kAddrRebuildDefaultRenderTarget, kAddrRebuildDefaultRenderTargetEnd, "rebuildDefaultRenderTarget", true);
        const bool sig1Ok =
            ru::mem::IsMemoryReadable(kAddrPostEnterFsCheck, sizeof(kSigPostEnterFs)) &&
            std::memcmp(reinterpret_cast<const void*>(kAddrPostEnterFsCheck), kSigPostEnterFs, sizeof(kSigPostEnterFs)) == 0;
        const bool sig2Ok =
            ru::mem::IsMemoryReadable(kAddrPostMonitorSwitchFsCheck, sizeof(kSigPostMonitorSwitchFs)) &&
            std::memcmp(reinterpret_cast<const void*>(kAddrPostMonitorSwitchFsCheck), kSigPostMonitorSwitchFs, sizeof(kSigPostMonitorSwitchFs)) == 0;
        if (pdataOk && sig1Ok) {
            const bool ok = ru::hooks::InstallMidHook(
                g_postEnterFsMidHook,
                kAddrPostEnterFsCheck,
                &OnPostEnterFullscreenMid,
                "Dx11RenderDevice::presentScreens(postEnterFs)");
            if (ok) {
                g_postEnterFsHooked = true;
            }
            bool ok2 = false;
            if (ok && sig2Ok) {
                ok2 = ru::hooks::InstallMidHook(
                    g_postMonitorSwitchFsMidHook,
                    kAddrPostMonitorSwitchFsCheck,
                    &OnPostEnterFullscreenMid,
                    "Dx11RenderDevice::presentScreens(postMonitorSwitchFs)");
            }
            if (ok) {
                ru::log::Debug("DisplayHub: Armed post-SetFullscreenState(TRUE) Flip Model ResizeBuffers hooks (enter=1, monSwitch=%d).",
                              ok2 ? 1 : 0);
            } else {
                ru::log::Warn("DisplayHub: Failed to arm post-SetFullscreenState(TRUE) mid-hook at 0x%llX.",
                              static_cast<unsigned long long>(kAddrPostEnterFsCheck));
            }
        } else {
            ru::log::Warn("DisplayHub: .pdata or signature mismatch at 0x%llX; skipping post-SetFullscreenState ResizeBuffers hook.",
                          static_cast<unsigned long long>(kAddrPostEnterFsCheck));
        }
    }
}

} // namespace ru::display
