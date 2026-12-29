// SPDX-License-Identifier: MIT
#include "core/Callbacks.h"
#include "core/CallbackList.h"

#include <atomic>
#include <cstddef>

namespace ru::events {
namespace {

using ru::CallbackList;

CallbackList<VoidCallback, 16u>             g_presentCallbacks{"PresentFrame"};
CallbackList<ClientUpdateCallback, 8u>      g_clientUpdateCallbacks{"ClientUpdate"};
CallbackList<PresentSwapChainCallback, 8u>  g_presentSwapChainCallbacks{"PresentSwapChain"};
CallbackList<VoidCallback, 16u>             g_periodicCallbacks{"PeriodicTick"};
CallbackList<WorldRenderSyncCallback, 16u>  g_worldRenderCallbacks{"WorldRenderSettingsSync"};
CallbackList<PostProcessAoCallback, 16u>    g_postProcessCallbacks{"PostProcessAoSync"};
CallbackList<ConfigChangedCallback, 24u>    g_configChangedCallbacks{"ConfigChanged"};
CallbackList<VemUpdatePostCallback, 8u>     g_vemUpdatePostCallbacks{"VemUpdatePost"};
CallbackList<WndProcObserver, 8u>           g_wndProcObservers{"WndProcObservers"};
CallbackList<VoidCallback, 64u>             g_cleanExitCallbacks{"CleanExit"};
CallbackList<VoidCallback, 8u>              g_subsystemPreInitCallbacks{"SubsystemPreInit"};
CallbackList<VoidCallback, 8u>              g_subsystemPostInitCallbacks{"SubsystemPostInit"};
std::atomic<MidHookWrapCallback>            g_midHookWrapCallback{nullptr};
std::atomic<HookRecordCallback>             g_hookRecordCallback{nullptr};
std::atomic<ScopedRegionWrapCallback>       g_antiLagWaitWrapCallback{nullptr};
std::atomic<ApplyWindowAndVSyncCallback>    g_applyWindowAndVSyncCallback{nullptr};
std::atomic<bool>                           g_cleanExitDispatched{false};

} // namespace

#define RU_DEFINE_VOID_EVENT(RegName, DispName, List)                \
    void RegName(VoidCallback fn) noexcept { (List).Register(fn); }  \
    void DispName() noexcept { (List).ForEach([](VoidCallback fn) { fn(); }); }

#define RU_DEFINE_ARG1_EVENT(RegName, DispName, CbType, ArgType, List) \
    void RegName(CbType fn) noexcept { (List).Register(fn); }          \
    void DispName(ArgType arg) noexcept { (List).ForEach([&](CbType fn) { fn(arg); }); }

#define RU_DEFINE_ARG2_EVENT(RegName, DispName, CbType, Arg1Type, Arg2Type, List) \
    void RegName(CbType fn) noexcept { (List).Register(fn); }                     \
    void DispName(Arg1Type a, Arg2Type b) noexcept { (List).ForEach([&](CbType fn) { fn(a, b); }); }

RU_DEFINE_VOID_EVENT(RegisterSubsystemPreInit,  DispatchSubsystemPreInit,  g_subsystemPreInitCallbacks)
RU_DEFINE_VOID_EVENT(RegisterSubsystemPostInit, DispatchSubsystemPostInit, g_subsystemPostInitCallbacks)
RU_DEFINE_VOID_EVENT(RegisterOnPresentFrame,    DispatchPresentFrame,      g_presentCallbacks)
RU_DEFINE_VOID_EVENT(RegisterOnPeriodicTick,    DispatchPeriodicTick,      g_periodicCallbacks)

RU_DEFINE_ARG1_EVENT(RegisterOnClientUpdate,            DispatchClientUpdate,            ClientUpdateCallback,    void*,                       g_clientUpdateCallbacks)
RU_DEFINE_ARG1_EVENT(RegisterOnWorldRenderSettingsSync, DispatchWorldRenderSettingsSync, WorldRenderSyncCallback, const WorldRenderSyncEvent&, g_worldRenderCallbacks)
RU_DEFINE_ARG1_EVENT(RegisterOnPostProcessAoSync,       DispatchPostProcessAoSync,       PostProcessAoCallback,   bool,                        g_postProcessCallbacks)
RU_DEFINE_ARG1_EVENT(RegisterOnConfigChanged,           DispatchConfigChanged,           ConfigChangedCallback,   const ru::Config&,           g_configChangedCallbacks)

RU_DEFINE_ARG2_EVENT(RegisterPresentSwapChainObserver,  DispatchPresentSwapChain,        PresentSwapChainCallback, void*, bool,        g_presentSwapChainCallbacks)
RU_DEFINE_ARG2_EVENT(RegisterOnVemUpdatePost,           DispatchVemUpdatePost,           VemUpdatePostCallback,    void*, const void*, g_vemUpdatePostCallbacks)

#undef RU_DEFINE_VOID_EVENT
#undef RU_DEFINE_ARG1_EVENT
#undef RU_DEFINE_ARG2_EVENT

void SetMidHookWrapCallback(MidHookWrapCallback fn) noexcept {
    g_midHookWrapCallback.store(fn, std::memory_order_release);
}

void* WrapMidHookIfObserved(uintptr_t target, void* origDetour, const char* label, bool hotWorker) noexcept {
    if (const MidHookWrapCallback fn = g_midHookWrapCallback.load(std::memory_order_acquire)) {
        if (void* wrapped = fn(target, origDetour, label, hotWorker)) {
            return wrapped;
        }
    }
    return origDetour;
}

void SetHookRecordCallback(HookRecordCallback fn) noexcept {
    g_hookRecordCallback.store(fn, std::memory_order_release);
}

void NotifyHookInstalled(uint8_t kind, uintptr_t target, const char* label) noexcept {
    if (const HookRecordCallback fn = g_hookRecordCallback.load(std::memory_order_acquire)) {
        fn(kind, target, label);
    }
}

void SetAntiLagWaitWrapCallback(ScopedRegionWrapCallback fn) noexcept {
    g_antiLagWaitWrapCallback.store(fn, std::memory_order_release);
}

void InvokeAntiLagWait(void (*fn)(void*), void* ctx) noexcept {
    if (fn == nullptr) {
        return;
    }
    if (const ScopedRegionWrapCallback wrap = g_antiLagWaitWrapCallback.load(std::memory_order_acquire)) {
        wrap(fn, ctx);
    } else {
        fn(ctx);
    }
}

void SetApplyWindowAndVSyncCallback(ApplyWindowAndVSyncCallback fn) noexcept {
    g_applyWindowAndVSyncCallback.store(fn, std::memory_order_release);
}

void InvokeApplyWindowAndVSync(uint32_t targetWidth, uint32_t targetHeight) noexcept {
    if (const ApplyWindowAndVSyncCallback fn = g_applyWindowAndVSyncCallback.load(std::memory_order_acquire)) {
        fn(targetWidth, targetHeight);
    }
}

void RegisterWndProcObserver(WndProcObserver fn) noexcept {
    g_wndProcObservers.Register(fn);
}

WndProcResult DispatchWndProcObservers(void* hwnd, uint32_t msg, uintptr_t wParam, intptr_t lParam) noexcept {
    const size_t n = g_wndProcObservers.Count();
    for (size_t i = 0u; i < n; ++i) {
        if (const WndProcObserver fn = g_wndProcObservers.slots[i].load(std::memory_order_acquire)) {
            const WndProcResult r = fn(hwnd, msg, wParam, lParam);
            if (r.handled) {
                return r;
            }
        }
    }
    return WndProcResult{};
}

void RegisterOnCleanExit(VoidCallback fn) noexcept {
    g_cleanExitCallbacks.Register(fn);
}

void DispatchCleanExit() noexcept {
    if (g_cleanExitDispatched.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // Run clean-exit callbacks in reverse (LIFO) registration order so upper-layer
    // consumers tear down before lower-layer providers and final log flush runs last.
    g_cleanExitCallbacks.ForEachReverse([](VoidCallback fn) { fn(); });
}

} // namespace ru::events
